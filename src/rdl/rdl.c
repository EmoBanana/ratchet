/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * rdl.c - compiler for the Ratchet rule language (see rdl.h).
 *
 * Code shape: r1 holds the context pointer the whole time, r0 holds the
 * reason code (which clause last lowered a cap), r2..r9 are an evaluation
 * stack for expressions. Conditions compile to forward jumps only, using
 * short-circuit jump-if-true / jump-if-false.
 */
#include "ratchet/rdl.h"
#include "ratchet/ctx.h"

#include <ctype.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- lexer ---------------- */

enum {
    TK_EOF = 0, TK_IDENT, TK_NUM, TK_STR,
    TK_LBRACE, TK_RBRACE, TK_LPAREN, TK_RPAREN, TK_COMMA,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PCT,
    TK_LT, TK_LE, TK_GT, TK_GE, TK_EQ, TK_NE
};

typedef struct {
    int      kind;
    char     text[64];
    uint64_t num;
    int      line;
} tok_t;

#define MAX_LABELS 512
#define MAX_FIXUPS 1024
#define FIRST_REG 2
#define LAST_REG 9

typedef struct { const char *p; int line; tok_t tok; } mark_t;

typedef struct {
    const char *src;
    const char *p;
    int         line;
    tok_t       tok;
    /* output */
    rt_insn_t  *code;
    size_t      n, cap;
    /* labels */
    long        label_pc[MAX_LABELS];
    int         nlabels;
    struct { size_t pc; int label; } fix[MAX_FIXUPS];
    int         nfix;
    int         sp;        /* next free expression register */
    int         clause;    /* reason code of the current cap */
    int         clause_counter;
    mark_t      lhs[256], rhs[256]; /* source spans of comparisons */
    rdl_result_t *out;
    jmp_buf     jb;
} cc_t;

static void die(cc_t *c, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void die(cc_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->out->err, sizeof c->out->err, fmt, ap);
    va_end(ap);
    c->out->err_line = c->tok.line ? c->tok.line : c->line;
    longjmp(c->jb, 1);
}

static void next(cc_t *c)
{
    const char *p = c->p;
    tok_t *t = &c->tok;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { if (*p == '\n') c->line++; p++; }
        if (*p == '#') { while (*p && *p != '\n') p++; continue; }
        break;
    }
    t->line = c->line;
    t->text[0] = 0;
    t->num = 0;
    if (!*p) { t->kind = TK_EOF; c->p = p; return; }
    if (isalpha((unsigned char)*p) || *p == '_') {
        size_t k = 0;
        while (isalnum((unsigned char)*p) || *p == '_') { if (k + 1 < sizeof t->text) t->text[k++] = *p; p++; }
        t->text[k] = 0;
        t->kind = TK_IDENT;
        c->p = p;
        return;
    }
    if (isdigit((unsigned char)*p)) {
        /* integer, hex, or decimal with a unit suffix */
        char *end;
        uint64_t whole = strtoull(p, &end, 0);
        uint64_t frac = 0, fracdiv = 1;
        const char *q = end;
        if (*q == '.' && !(q > p + 1 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))) {
            q++;
            while (isdigit((unsigned char)*q)) {
                if (fracdiv < 1000000) { frac = frac * 10 + (uint64_t)(*q - '0'); fracdiv *= 10; }
                q++;
            }
        }
        if (!strncmp(q, "kmh", 3) && !isalnum((unsigned char)q[3])) {
            /* km/h -> mm/s: x * 1e6 / 3600 */
            t->num = (whole * 1000000 + frac * 1000000 / fracdiv) / 3600;
            q += 3;
        } else if (!strncmp(q, "mm", 2) && !isalnum((unsigned char)q[2])) {
            if (fracdiv != 1) { c->p = q; die(c, "millimetres must be whole numbers"); }
            t->num = whole; q += 2;
        } else if (*q == 'm' && !isalnum((unsigned char)q[1])) {
            t->num = whole * 1000 + frac * 1000 / fracdiv; q += 1;
        } else if (*q == 's' && !isalnum((unsigned char)q[1])) {
            t->num = whole * 1000 + frac * 1000 / fracdiv; q += 1; /* seconds -> ms */
        } else {
            if (fracdiv != 1) { c->p = q; die(c, "decimals need a unit, like 1.5m"); }
            t->num = whole;
        }
        if (isalpha((unsigned char)*q)) { c->p = q; die(c, "unknown unit after number (use mm, m, kmh)"); }
        t->kind = TK_NUM;
        c->p = q;
        return;
    }
    if (*p == '"') {
        size_t k = 0;
        p++;
        while (*p && *p != '"' && *p != '\n') { if (k + 1 < sizeof t->text) t->text[k++] = *p; p++; }
        if (*p != '"') { c->p = p; die(c, "unterminated string"); }
        p++;
        t->text[k] = 0;
        t->kind = TK_STR;
        c->p = p;
        return;
    }
    switch (*p) {
    case '{': t->kind = TK_LBRACE; p++; break;
    case '}': t->kind = TK_RBRACE; p++; break;
    case '(': t->kind = TK_LPAREN; p++; break;
    case ')': t->kind = TK_RPAREN; p++; break;
    case ',': t->kind = TK_COMMA; p++; break;
    case '+': t->kind = TK_PLUS; p++; break;
    case '-': t->kind = TK_MINUS; p++; break;
    case '*': t->kind = TK_STAR; p++; break;
    case '/': t->kind = TK_SLASH; p++; break;
    case '%': t->kind = TK_PCT; p++; break;
    case '<': if (p[1] == '=') { t->kind = TK_LE; p += 2; } else { t->kind = TK_LT; p++; } break;
    case '>': if (p[1] == '=') { t->kind = TK_GE; p += 2; } else { t->kind = TK_GT; p++; } break;
    case '=': if (p[1] == '=') { t->kind = TK_EQ; p += 2; } else { c->p = p; die(c, "use == to compare"); } break;
    case '!': if (p[1] == '=') { t->kind = TK_NE; p += 2; } else { c->p = p; die(c, "use != or not"); } break;
    default: c->p = p; die(c, "unexpected character '%c'", *p);
    }
    c->p = p;
}

static int is_kw(cc_t *c, const char *kw) { return c->tok.kind == TK_IDENT && !strcmp(c->tok.text, kw); }
static void want(cc_t *c, int kind, const char *what)
{
    if (c->tok.kind != kind) die(c, "expected %s", what);
    next(c);
}

/* ---------------- emitter ---------------- */

static void emit(cc_t *c, rt_insn_t i)
{
    if (c->n >= RT_MAX_INSNS) die(c, "rule is too long (more than %d instructions)", RT_MAX_INSNS);
    if (c->n == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 64;
        rt_insn_t *p = realloc(c->code, nc * sizeof *p);
        if (!p) die(c, "out of memory");
        c->code = p; c->cap = nc;
    }
    c->code[c->n++] = i;
}

static int new_label(cc_t *c)
{
    if (c->nlabels >= MAX_LABELS) die(c, "rule is too complex");
    c->label_pc[c->nlabels] = -1;
    return c->nlabels++;
}
static void place(cc_t *c, int l) { c->label_pc[l] = (long)c->n; }
static void emit_jump(cc_t *c, rt_insn_t i, int label)
{
    if (c->nfix >= MAX_FIXUPS) die(c, "rule is too complex");
    c->fix[c->nfix].pc = c->n;
    c->fix[c->nfix].label = label;
    c->nfix++;
    emit(c, i);
}

static int push_reg(cc_t *c)
{
    if (c->sp > LAST_REG) die(c, "expression is nested too deeply");
    return c->sp++;
}
static void pop_reg(cc_t *c) { c->sp--; }

static void load_const(cc_t *c, int reg, uint64_t v)
{
    if (v <= 0x7FFFFFFFull) emit(c, RT_MOV64_IMM(reg, (int32_t)v));
    else {
        emit(c, rt_mk(RT_LDDW, reg, 0, 0, (int32_t)(uint32_t)v));
        emit(c, rt_mk(0, 0, 0, 0, (int32_t)(uint32_t)(v >> 32)));
    }
}

/* ---------------- expressions ---------------- */
/* An expression leaves its value in a freshly pushed register. A pure
 * constant is folded and returned with is_const set and no register. */

typedef struct { int is_const; uint64_t k; int reg; } val_t;

static val_t expr(cc_t *c);

static void materialize(cc_t *c, val_t *v)
{
    if (v->is_const) { v->reg = push_reg(c); load_const(c, v->reg, v->k); v->is_const = 0; }
}

static int flag_bit(const char *name, uint32_t *bit)
{
    if (!strcmp(name, "rain")) { *bit = RT_FLAG_RAIN; return 1; }
    if (!strcmp(name, "night")) { *bit = RT_FLAG_NIGHT; return 1; }
    if (!strcmp(name, "estop_test")) { *bit = RT_FLAG_ESTOP_TEST; return 1; }
    if (!strcmp(name, "maintenance")) { *bit = RT_FLAG_MAINT; return 1; }
    return 0;
}

static val_t atom(cc_t *c)
{
    val_t v = {0, 0, 0};
    if (c->tok.kind == TK_NUM) { v.is_const = 1; v.k = c->tok.num; next(c); return v; }
    if (c->tok.kind == TK_LPAREN) { next(c); v = expr(c); want(c, TK_RPAREN, "')'"); return v; }
    if (c->tok.kind == TK_IDENT) {
        char name[64];
        const rt_field_t *f;
        int name_line = c->tok.line;   /* the name's own line, for errors */
        snprintf(name, sizeof name, "%s", c->tok.text);
        next(c);
        if (!strcmp(name, "min") || !strcmp(name, "max")) {
            val_t a, b;
            int is_min = name[1] == 'i';
            int skip;
            want(c, TK_LPAREN, "'(' after min/max");
            a = expr(c);
            want(c, TK_COMMA, "',' in min/max");
            b = expr(c);
            want(c, TK_RPAREN, "')'");
            if (a.is_const && b.is_const) {
                v.is_const = 1;
                v.k = is_min ? (a.k < b.k ? a.k : b.k) : (a.k > b.k ? a.k : b.k);
                return v;
            }
            /* a in reg; if b is "better", copy it over */
            if (a.is_const) { val_t t = a; a = b; b = t; }  /* commutative */
            skip = new_label(c);
            if (b.is_const && b.k <= 0x7FFFFFFFull) {
                /* min: if a <= k keep a, else a = k */
                emit_jump(c, RT_JMP_IMM(is_min ? RT_JLE : RT_JGE, a.reg, (int32_t)b.k, 0), skip);
                emit(c, RT_MOV64_IMM(a.reg, (int32_t)b.k));
            } else {
                materialize(c, &b);
                emit_jump(c, RT_JMP_REG(is_min ? RT_JLE : RT_JGE, a.reg, b.reg, 0), skip);
                emit(c, RT_MOV64_REG(a.reg, b.reg));
                pop_reg(c);
            }
            place(c, skip);
            return a;
        }
        if (!strcmp(name, "nobody")) { v.is_const = 1; v.k = RT_NONE; return v; }
        f = rt_field_by_name(name);
        if (!f) { c->tok.line = name_line; die(c, "unknown name '%s' (inputs are fields like person_mm, req_speed, load_kg)", name); }
        v.reg = push_reg(c);
        emit(c, RT_LDXW(v.reg, 1, (int16_t)f->offset));
        return v;
    }
    die(c, "expected a number, an input name, min(...) or max(...)");
}

static val_t binop(cc_t *c, val_t a, int tk, val_t b)
{
    uint8_t op;
    switch (tk) {
    case TK_PLUS: op = RT_ADD; break;
    case TK_MINUS: op = RT_SUB; break;
    case TK_STAR: op = RT_MUL; break;
    case TK_SLASH: op = RT_DIV; break;
    default: op = RT_MOD; break;
    }
    if (a.is_const && b.is_const) {
        val_t r = {1, 0, 0};
        switch (op) {
        case RT_ADD: r.k = a.k + b.k; break;
        case RT_SUB: r.k = a.k >= b.k ? a.k - b.k : 0; break;
        case RT_MUL: r.k = a.k * b.k; break;
        case RT_DIV: if (!b.k) die(c, "division by zero"); r.k = a.k / b.k; break;
        default: if (!b.k) die(c, "division by zero"); r.k = a.k % b.k; break;
        }
        return r;
    }
    if (op == RT_SUB) {
        /* saturating subtract: below zero becomes 0, never wraps to a huge
         * number. a - b where a < b -> 0. */
        int skip;
        materialize(c, &a);
        skip = new_label(c);
        if (b.is_const && b.k <= 0x7FFFFFFFull) {
            int done = new_label(c);
            emit_jump(c, RT_JMP_IMM(RT_JGE, a.reg, (int32_t)b.k, 0), skip);
            emit(c, RT_MOV64_IMM(a.reg, 0));
            emit_jump(c, RT_JA_(0), done);
            place(c, skip);
            emit(c, RT_ALU64_IMM(RT_SUB, a.reg, (int32_t)b.k));
            place(c, done);
        } else {
            int done = new_label(c);
            materialize(c, &b);
            emit_jump(c, RT_JMP_REG(RT_JGE, a.reg, b.reg, 0), skip);
            emit(c, RT_MOV64_IMM(a.reg, 0));
            emit_jump(c, RT_JA_(0), done);
            place(c, skip);
            emit(c, RT_ALU64_REG(RT_SUB, a.reg, b.reg));
            place(c, done);
            if (a.reg > b.reg) { emit(c, RT_MOV64_REG(b.reg, a.reg)); a.reg = b.reg; }
            pop_reg(c);
        }
        return a;
    }
    if (a.is_const && (op == RT_ADD || op == RT_MUL)) { val_t t = a; a = b; b = t; }
    materialize(c, &a);
    if (b.is_const && b.k <= 0x7FFFFFFFull) {
        if ((op == RT_DIV || op == RT_MOD) && b.k == 0) die(c, "division by zero");
        emit(c, RT_ALU64_IMM(op, a.reg, (int32_t)b.k));
    } else {
        materialize(c, &b);
        emit(c, RT_ALU64_REG(op, a.reg, b.reg));
        /* keep the evaluation stack ordered: result goes in the lower slot */
        if (a.reg > b.reg) { emit(c, RT_MOV64_REG(b.reg, a.reg)); a.reg = b.reg; }
        pop_reg(c);
    }
    return a;
}

static val_t term(cc_t *c)
{
    val_t a = atom(c);
    while (c->tok.kind == TK_STAR || c->tok.kind == TK_SLASH || c->tok.kind == TK_PCT) {
        int tk = c->tok.kind;
        val_t b;
        next(c);
        b = atom(c);
        a = binop(c, a, tk, b);
    }
    return a;
}

static val_t expr(cc_t *c)
{
    val_t a = term(c);
    while (c->tok.kind == TK_PLUS || c->tok.kind == TK_MINUS) {
        int tk = c->tok.kind;
        val_t b;
        next(c);
        b = term(c);
        a = binop(c, a, tk, b);
    }
    return a;
}

/* ---------------- conditions ---------------- */
/* Conditions are parsed into a small tree first, then compiled with
 * jump-if-false / jump-if-true. */

enum { C_CMP, C_FLAG, C_AND, C_OR, C_NOT, C_TRUE };

typedef struct cnode {
    int kind;
    int relop;             /* C_CMP: TK_LT.. */
    uint32_t bit;          /* C_FLAG */
    struct cnode *a, *b;
} cnode_t;

#define MAX_CNODES 256 /* == size of cc_t.lhs */
static cnode_t *cnew(cc_t *c, cnode_t *pool, int *np, int kind)
{
    cnode_t *n;
    if (*np >= MAX_CNODES) die(c, "condition is too complex");
    n = &pool[(*np)++];
    memset(n, 0, sizeof *n);
    n->kind = kind;
    return n;
}

/* skip an expression without emitting code, to find where it ends */
static void skip_expr(cc_t *c)
{
    int depth = 0;
    for (;;) {
        int k = c->tok.kind;
        if (k == TK_EOF) die(c, "unexpected end of rule in condition");
        if (k == TK_LPAREN) depth++;
        else if (k == TK_RPAREN) { if (depth == 0) return; depth--; }
        else if (depth == 0 && (k == TK_LT || k == TK_LE || k == TK_GT || k == TK_GE ||
                                k == TK_EQ || k == TK_NE || k == TK_LBRACE || k == TK_COMMA)) return;
        else if (depth == 0 && k == TK_IDENT && (!strcmp(c->tok.text, "and") || !strcmp(c->tok.text, "or"))) return;
        next(c);
    }
}

static cnode_t *cond_or(cc_t *c, cnode_t *pool, int *np);
static cnode_t *cond_primary(cc_t *c, cnode_t *pool, int *np);
static mark_t mark(cc_t *c) { mark_t m; m.p = c->p; m.line = c->line; m.tok = c->tok; return m; }
static void restore(cc_t *c, mark_t m) { c->p = m.p; c->line = m.line; c->tok = m.tok; }

static cnode_t *cond_atom(cc_t *c, cnode_t *pool, int *np)
{
    cnode_t *n;
    uint32_t bit;
    if (is_kw(c, "not")) {
        next(c);
        n = cnew(c, pool, np, C_NOT);
        n->a = cond_primary(c, pool, np);
        return n;
    }
    if (is_kw(c, "always")) { next(c); return cnew(c, pool, np, C_TRUE); }
    if (c->tok.kind == TK_IDENT && flag_bit(c->tok.text, &bit)) {
        n = cnew(c, pool, np, C_FLAG);
        n->bit = bit;
        next(c);
        return n;
    }
    die(c, "expected a condition");
}

/* A comparison remembers where its two expressions start in the source
 * and re-reads them when the code is emitted. */

static cnode_t *cond_primary(cc_t *c, cnode_t *pool, int *np)
{
    cnode_t *n;
    int idx;
    int rel;
    if (is_kw(c, "not") || is_kw(c, "always") ||
        (c->tok.kind == TK_IDENT && flag_bit(c->tok.text, &(uint32_t){0})))
        return cond_atom(c, pool, np);
    n = cnew(c, pool, np, C_CMP);
    idx = (int)(n - pool);
    c->lhs[idx] = mark(c);
    skip_expr(c);
    rel = c->tok.kind;
    if (rel != TK_LT && rel != TK_LE && rel != TK_GT && rel != TK_GE && rel != TK_EQ && rel != TK_NE)
        die(c, "expected a comparison like person_mm < 3m");
    n->relop = rel;
    next(c);
    c->rhs[idx] = mark(c);
    skip_expr(c);
    return n;
}

static cnode_t *cond_and(cc_t *c, cnode_t *pool, int *np)
{
    cnode_t *a = cond_primary(c, pool, np);
    while (is_kw(c, "and")) {
        cnode_t *n;
        next(c);
        n = cnew(c, pool, np, C_AND);
        n->a = a;
        n->b = cond_primary(c, pool, np);
        a = n;
    }
    return a;
}

static cnode_t *cond_or(cc_t *c, cnode_t *pool, int *np)
{
    cnode_t *a = cond_and(c, pool, np);
    while (is_kw(c, "or")) {
        cnode_t *n;
        next(c);
        n = cnew(c, pool, np, C_OR);
        n->a = a;
        n->b = cond_and(c, pool, np);
        a = n;
    }
    return a;
}

static uint8_t relop_jmp(int relop, int negate)
{
    switch (relop) {
    case TK_LT: return negate ? RT_JGE : RT_JLT;
    case TK_LE: return negate ? RT_JGT : RT_JLE;
    case TK_GT: return negate ? RT_JLE : RT_JGT;
    case TK_GE: return negate ? RT_JLT : RT_JGE;
    case TK_EQ: return negate ? RT_JNE : RT_JEQ;
    default:    return negate ? RT_JEQ : RT_JNE;
    }
}

static void jcond(cc_t *c, cnode_t *pool, cnode_t *n, int label, int jump_if);

static void emit_cmp(cc_t *c, cnode_t *pool, cnode_t *n, int label, int jump_if)
{
    int idx = (int)(n - pool);
    mark_t save = mark(c);
    val_t a, b;
    uint8_t jop = relop_jmp(n->relop, !jump_if);
    restore(c, c->lhs[idx]);
    a = expr(c);
    restore(c, c->rhs[idx]);
    b = expr(c);
    restore(c, save);
    if (a.is_const && b.is_const) {
        int truth;
        switch (n->relop) {
        case TK_LT: truth = a.k < b.k; break;
        case TK_LE: truth = a.k <= b.k; break;
        case TK_GT: truth = a.k > b.k; break;
        case TK_GE: truth = a.k >= b.k; break;
        case TK_EQ: truth = a.k == b.k; break;
        default: truth = a.k != b.k; break;
        }
        if (truth == jump_if) emit_jump(c, RT_JA_(0), label);
        return;
    }
    if (a.is_const) {
        /* k OP x  ==  x OP' k */
        val_t t = a; a = b; b = t;
        switch (n->relop) {
        case TK_LT: jop = relop_jmp(TK_GT, !jump_if); break;
        case TK_LE: jop = relop_jmp(TK_GE, !jump_if); break;
        case TK_GT: jop = relop_jmp(TK_LT, !jump_if); break;
        case TK_GE: jop = relop_jmp(TK_LE, !jump_if); break;
        default: break;
        }
    }
    if (b.is_const && b.k <= 0x7FFFFFFFull) {
        emit_jump(c, RT_JMP_IMM(jop, a.reg, (int32_t)b.k, 0), label);
        pop_reg(c);
    } else {
        materialize(c, &b);
        emit_jump(c, RT_JMP_REG(jop, a.reg, b.reg, 0), label);
        pop_reg(c);
        pop_reg(c);
    }
}

/* jump to label when the condition's truth equals jump_if, else fall through */
static void jcond(cc_t *c, cnode_t *pool, cnode_t *n, int label, int jump_if)
{
    switch (n->kind) {
    case C_TRUE:
        if (jump_if) emit_jump(c, RT_JA_(0), label);
        return;
    case C_FLAG: {
        int r = push_reg(c);
        emit(c, RT_LDXW(r, 1, (int16_t)offsetof(ratchet_ctx_t, flags)));
        if (jump_if) {
            emit_jump(c, rt_mk(RT_JMP | RT_JSET | RT_K, r, 0, 0, (int32_t)n->bit), label);
        } else {
            /* jump-if-false: JSET hops over an unconditional jump */
            int cont = new_label(c);
            emit_jump(c, rt_mk(RT_JMP | RT_JSET | RT_K, r, 0, 0, (int32_t)n->bit), cont);
            emit_jump(c, RT_JA_(0), label);
            place(c, cont);
        }
        pop_reg(c);
        return;
    }
    case C_NOT:
        jcond(c, pool, n->a, label, !jump_if);
        return;
    case C_AND:
        if (!jump_if) { jcond(c, pool, n->a, label, 0); jcond(c, pool, n->b, label, 0); }
        else { int m = new_label(c); jcond(c, pool, n->a, m, 0); jcond(c, pool, n->b, label, 1); place(c, m); }
        return;
    case C_OR:
        if (jump_if) { jcond(c, pool, n->a, label, 1); jcond(c, pool, n->b, label, 1); }
        else { int m = new_label(c); jcond(c, pool, n->a, m, 1); jcond(c, pool, n->b, label, 0); place(c, m); }
        return;
    default:
        emit_cmp(c, pool, n, label, jump_if);
    }
}

/* ---------------- statements ---------------- */

static void block(cc_t *c);

static void stmt_cap(cc_t *c)
{
    const rt_field_t *f;
    val_t v;
    int skip, cur;
    next(c); /* 'cap' */
    if (c->tok.kind != TK_IDENT) die(c, "expected speed, force or accel after cap");
    f = rt_field_by_name(c->tok.text);
    if (!f) die(c, "unknown cap '%s' (use speed, force or accel)", c->tok.text);
    if (!f->is_cap)
        die(c, "'%s' is an input, not a cap; rules can only lower caps (speed, force, accel)", c->tok.text);
    next(c);
    v = expr(c);
    materialize(c, &v);
    /* lower only: if v >= current cap, leave it alone */
    cur = push_reg(c);
    emit(c, RT_LDXW(cur, 1, (int16_t)f->offset));
    skip = new_label(c);
    emit_jump(c, RT_JMP_REG(RT_JGE, v.reg, cur, 0), skip);
    emit(c, RT_STXW(1, (int16_t)f->offset, v.reg));
    emit(c, RT_MOV64_IMM(0, c->clause));
    place(c, skip);
    pop_reg(c);
    pop_reg(c);
}

static void stmt_when(cc_t *c)
{
    cnode_t pool[MAX_CNODES];
    int np = 0;
    cnode_t *cond;
    int lfalse = new_label(c);
    next(c); /* 'when' */
    cond = cond_or(c, pool, &np);
    if (c->tok.kind != TK_LBRACE) die(c, "expected '{' after the condition");
    jcond(c, pool, cond, lfalse, 0);
    block(c);
    if (is_kw(c, "else")) {
        int lend = new_label(c);
        emit_jump(c, RT_JA_(0), lend);
        place(c, lfalse);
        next(c);
        block(c);
        place(c, lend);
    } else {
        place(c, lfalse);
    }
}

static void block(cc_t *c)
{
    want(c, TK_LBRACE, "'{'");
    while (c->tok.kind != TK_RBRACE) {
        if (c->tok.kind == TK_EOF) die(c, "missing '}'");
        if (is_kw(c, "cap")) { c->clause = ++c->clause_counter; stmt_cap(c); }
        else if (is_kw(c, "when")) stmt_when(c);
        else die(c, "expected 'cap' or 'when' inside a block");
    }
    next(c);
}

int rdl_compile(const char *src, rdl_result_t *out)
{
    cc_t *c = calloc(1, sizeof *c);
    int k;
    if (!c) return -1;
    memset(out, 0, sizeof *out);
    c->src = src; c->p = src; c->line = 1; c->sp = FIRST_REG; c->out = out;
    if (setjmp(c->jb)) {
        free(c->code);
        free(c);
        return -1;
    }
    next(c);
    emit(c, RT_MOV64_IMM(0, 0));
    if (is_kw(c, "rule")) {
        next(c);
        if (c->tok.kind != TK_STR) die(c, "expected a quoted rule name");
        snprintf(out->name, sizeof out->name, "%s", c->tok.text);
        next(c);
    }
    while (c->tok.kind != TK_EOF) {
        if (is_kw(c, "cap")) { c->clause = ++c->clause_counter; stmt_cap(c); }
        else if (is_kw(c, "when")) stmt_when(c);
        else die(c, "expected 'when' or 'cap' (got '%s')", c->tok.text[0] ? c->tok.text : "symbol");
    }
    emit(c, RT_EXIT_());
    for (k = 0; k < c->nfix; k++) {
        long t = c->label_pc[c->fix[k].label];
        long off = t - (long)c->fix[k].pc - 1;
        if (t < 0 || off < 0) die(c, "internal error: unresolved jump");
        c->code[c->fix[k].pc].off = (int16_t)off;
    }
    out->err_line = 0;
    out->code = c->code;
    out->n = c->n;
    free(c);
    return 0;
}
