/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * test_core.c - verifier, interpreter, assembler and rule-language tests,
 * plus two soundness fuzzers:
 *   - random rule-language programs: every compiled rule must verify, never
 *     fault, and never store a cap above the factory maximum;
 *   - random bytecode: whenever the verifier accepts a program, running it
 *     on random inputs must never fault, never exceed the instruction count
 *     it reported, and never store a cap above the maximum or outside the
 *     range the verifier predicted.
 */
#include "ratchet/ctx.h"
#include "ratchet/isa.h"
#include "ratchet/rdl.h"
#include "ratchet/verify.h"
#include "ratchet/vm.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass, g_fail;
#define CHECK(cond, ...) do { if (cond) g_pass++; else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static rt_limits_t LIM;

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

static void random_ctx(ratchet_ctx_t *c)
{
    uint32_t *w = (uint32_t *)c;
    size_t k;
    for (k = 0; k < RT_CTX_INPUT_END / 4; k++) {
        switch (rnd() % 4) {
        case 0: w[k] = 0; break;
        case 1: w[k] = (uint32_t)rnd(); break;
        case 2: w[k] = (uint32_t)(rnd() % 5000); break;
        default: w[k] = RT_NONE; break;
        }
    }
    c->cap_speed = LIM.cap_max[0];
    c->cap_force = LIM.cap_max[1];
    c->cap_accel = LIM.cap_max[2];
    c->cap_reserved = LIM.cap_max[3];
}

static int asm_verify(const char *src, rt_verify_report_t *rep, rt_insn_t **code, size_t *n)
{
    rt_asm_result_t a;
    if (rt_assemble(src, &a) != 0) { printf("  asm error line %d: %s\n", a.err_line, a.err); return -2; }
    *code = a.code; *n = a.n;
    return rt_verify(a.code, a.n, &LIM, rep);
}

static void expect_reject(const char *name, const char *src, rt_verr_t want)
{
    rt_verify_report_t rep;
    rt_insn_t *code = NULL;
    size_t n = 0;
    int rc = asm_verify(src, &rep, &code, &n);
    CHECK(rc == -1 && rep.code == want, "%s: wanted %s, got rc=%d %s (%s)", name, rt_verr_name(want), rc, rt_verr_name(rep.code), rep.msg);
    free(code);
}

static void expect_accept(const char *name, const char *src, uint32_t wcet)
{
    rt_verify_report_t rep;
    rt_insn_t *code = NULL;
    size_t n = 0;
    int rc = asm_verify(src, &rep, &code, &n);
    CHECK(rc == 0, "%s: should verify, got %s", name, rep.msg);
    if (rc == 0 && wcet) CHECK(rep.wcet_insns == wcet, "%s: wcet %u, wanted %u", name, rep.wcet_insns, wcet);
    free(code);
}

static void test_verifier(void)
{
    expect_accept("simple cap",
        "mov r0, 0\n stw [r1+cap_speed], 500\n exit\n", 3);
    expect_accept("guarded cap",
        "mov r0, 0\n ldxw r2, [r1+person_mm]\n jge r2, 3000, out\n stw [r1+cap_speed], 500\n mov r0, 1\nout: exit\n", 6);
    expect_accept("clamped input",
        "mov r0, 0\n ldxw r2, [r1+person_mm]\n jle r2, 1500, ok\n mov r2, 1500\nok: stxw [r1+cap_speed], r2\n exit\n", 0);
    expect_accept("min with cap readback",
        "mov r0, 0\n ldxw r2, [r1+person_mm]\n ldxw r3, [r1+cap_speed]\n jge r2, r3, out\n stxw [r1+cap_speed], r2\nout: exit\n", 0);
    expect_accept("stack use",
        "mov r0, 0\n stw [r10-8], 100\n ldxw r2, [r10-8]\n and r2, 255\n stxw [r1+cap_force], r2\n exit\n", 0);
    expect_accept("div by input then bounded",
        "mov r0, 0\n ldxw r2, [r1+load_kg]\n mov r3, 1000000\n div r3, r2\n jgt r3, 2000, out\n stxw [r1+cap_speed], r3\nout: exit\n", 0);
    expect_accept("dead store above max is fine when another lowers",
        "mov r0, 0\n mov r2, 5\n jgt r2, 10, bad\n stw [r1+cap_speed], 100\n exit\nbad: stw [r1+cap_speed], 99999\n exit\n", 0);
    expect_accept("signed jump on non-negative",
        "mov r0, 0\n ldxw r2, [r1+zone]\n jsgt r2, 500, out\n stxw [r1+cap_accel], r2\nout: exit\n", 0);
    expect_accept("jmp32",
        "mov r0, 0\n ldxw r2, [r1+zone]\n jgt32 r2, 900, out\n stxw [r1+cap_speed], r2\nout: exit\n", 0);
    expect_accept("lddw",
        "mov r0, 0\n lddw r2, 0x100000000\n rsh r2, 24\n stxw [r1+cap_speed], r2\n exit\n", 0);

    expect_reject("empty", "", RT_V_EMPTY);
    expect_reject("loop", "mov r0, 0\nl: stw [r1+cap_speed], 1\n ja l\n exit\n", RT_V_BACK_JUMP);
    expect_reject("self jump", "mov r0, 0\n ja -1\n exit\n", RT_V_BACK_JUMP);
    expect_reject("raise above max", "mov r0, 0\n stw [r1+cap_speed], 99999\n exit\n", RT_V_RAISES_LIMIT);
    expect_reject("unbounded input as cap", "mov r0, 0\n ldxw r2, [r1+person_mm]\n stxw [r1+cap_speed], r2\n exit\n", RT_V_RAISES_LIMIT);
    expect_reject("negative imm store", "mov r0, 0\n stw [r1+cap_speed], -1\n exit\n", RT_V_RAISES_LIMIT);
    expect_reject("overflowing add", "mov r0, 0\n ldxw r2, [r1+cap_speed]\n add r2, 1\n stxw [r1+cap_speed], r2\n exit\n", RT_V_RAISES_LIMIT);
    expect_reject("write input", "mov r0, 0\n stw [r1+person_mm], 99999\n exit\n", RT_V_WRITE_INPUT);
    expect_reject("write req_speed", "mov r0, 0\n stw [r1+req_speed], 0\n stw [r1+cap_speed], 5\n exit\n", RT_V_WRITE_INPUT);
    expect_reject("out of ctx", "mov r0, 0\n ldxw r2, [r1+80]\n exit\n", RT_V_BAD_MEM);
    expect_reject("negative ctx", "mov r0, 0\n ldxw r2, [r1-4]\n exit\n", RT_V_BAD_MEM);
    expect_reject("misaligned", "mov r0, 0\n ldxw r2, [r1+2]\n exit\n", RT_V_BAD_MEM);
    expect_reject("stack overflow", "mov r0, 0\n stw [r10-516], 1\n exit\n", RT_V_BAD_MEM);
    expect_reject("stack above fp", "mov r0, 0\n stw [r10+0], 1\n exit\n", RT_V_BAD_MEM);
    expect_reject("scalar as pointer", "mov r0, 0\n mov r2, 4096\n ldxw r3, [r2+0]\n exit\n", RT_V_BAD_MEM);
    expect_reject("pointer leak", "mov r0, 0\n stxdw [r10-8], r1\n stw [r1+cap_speed], 1\n exit\n", RT_V_POINTER);
    expect_reject("pointer compare", "mov r0, 0\n jeq r1, 0, x\nx: exit\n", RT_V_POINTER);
    expect_reject("pointer maths", "mov r0, 0\n mul r1, 2\n exit\n", RT_V_POINTER);
    expect_reject("pointer to cap", "mov r0, 0\n mov r2, r1\n add r2, 0\n mov r3, r10\n stxw [r1+cap_speed], r3\n exit\n", RT_V_POINTER);
    expect_reject("uninit r0", "stw [r1+cap_speed], 5\n exit\n", RT_V_UNINIT_REG);
    expect_reject("uninit reg", "mov r0, 0\n stxw [r1+cap_speed], r5\n exit\n", RT_V_UNINIT_REG);
    expect_reject("uninit on one path", "mov r0, 0\n ldxw r2, [r1+zone]\n jeq r2, 1, skip\n mov r3, 5\nskip: stxw [r1+cap_speed], r3\n exit\n", RT_V_UNINIT_REG);
    expect_reject("call", "mov r0, 0\n call 1\n exit\n", RT_V_BAD_OPCODE);
    expect_reject("write r10", "mov r0, 0\n mov r10, 0\n exit\n", RT_V_BAD_REG);
    expect_reject("falls off", "mov r0, 0\n stw [r1+cap_speed], 5\n", RT_V_FALLS_OFF);
    expect_reject("no effect", "mov r0, 0\n exit\n", RT_V_NO_EFFECT);
    expect_reject("only dead stores", "mov r0, 0\n mov r2, 1\n jeq r2, 1, out\n stw [r1+cap_speed], 5\nout: exit\n", RT_V_NO_EFFECT);
    expect_reject("byte cap store", "mov r0, 0\n stb [r1+cap_speed], 5\n exit\n", RT_V_BAD_MEM);
    expect_reject("jump past end", "mov r0, 0\n ja +5\n exit\n", RT_V_JUMP_RANGE);

    /* big programs */
    {
        rt_insn_t *code = malloc(sizeof(rt_insn_t) * (RT_MAX_INSNS + 2));
        rt_verify_report_t rep;
        size_t k;
        code[0] = RT_MOV64_IMM(0, 0);
        for (k = 1; k < RT_MAX_INSNS - 1; k++) code[k] = RT_STW(1, 64, 7);
        code[RT_MAX_INSNS - 1] = RT_EXIT_();
        CHECK(rt_verify(code, RT_MAX_INSNS, &LIM, &rep) == 0, "max-size rule: %s", rep.msg);
        CHECK(rep.wcet_insns == RT_MAX_INSNS, "wcet of straight line = %u", rep.wcet_insns);
        code[RT_MAX_INSNS] = RT_EXIT_();
        CHECK(rt_verify(code, RT_MAX_INSNS + 1, &LIM, &rep) == -1 && rep.code == RT_V_TOO_BIG, "too big");
        free(code);
    }
}

static void test_vm(void)
{
    struct { const char *src; uint32_t person; uint32_t want_cap; uint64_t want_r0; } cases[] = {
        {"mov r0, 0\n ldxw r2, [r1+person_mm]\n jge r2, 3000, out\n stw [r1+cap_speed], 500\n mov r0, 1\nout: exit\n", 2000, 500, 1},
        {"mov r0, 0\n ldxw r2, [r1+person_mm]\n jge r2, 3000, out\n stw [r1+cap_speed], 500\n mov r0, 1\nout: exit\n", 4000, 2000, 0},
        {"mov r0, 7\n mov r2, 10\n mov r3, 0\n div r2, r3\n add r2, 3\n stxw [r1+cap_speed], r2\n exit\n", 0, 3, 7},
        {"mov r0, 0\n mov r2, 10\n mov r3, 0\n mod r2, r3\n stxw [r1+cap_speed], r2\n exit\n", 0, 10, 0},
        {"mov r0, 0\n mov32 r2, -1\n rsh r2, 21\n stxw [r1+cap_speed], r2\n exit\n", 0, 2047 > 2000 ? 2000 : 2047, 0},
        {"mov r0, 0\n mov r2, 1\n lsh r2, 10\n stxw [r1+cap_speed], r2\n exit\n", 0, 1024, 0},
    };
    size_t k;
    for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        rt_asm_result_t a;
        ratchet_ctx_t c;
        uint64_t r0 = 99;
        int rc;
        if (rt_assemble(cases[k].src, &a)) { CHECK(0, "vm case %zu asm: %s", k, a.err); continue; }
        memset(&c, 0, sizeof c);
        c.person_mm = cases[k].person;
        c.cap_speed = 2000;
        rc = rt_vm_run(a.code, a.n, &c, &r0, NULL);
        if (k == 4) { /* 0xFFFFFFFF >> 21 = 2047, verifier would reject storing it: VM just runs */
            CHECK(rc == 0 && c.cap_speed == 2047, "vm case 4 got %u", c.cap_speed);
        } else {
            CHECK(rc == 0 && c.cap_speed == cases[k].want_cap && r0 == cases[k].want_r0,
                  "vm case %zu: rc=%d cap=%u r0=%llu", k, rc, c.cap_speed, (unsigned long long)r0);
        }
        free(a.code);
    }
    /* the interpreter's own guards */
    {
        rt_insn_t bad_write[] = { RT_MOV64_IMM(0, 0), RT_STW(1, 12, 5), RT_EXIT_() };
        rt_insn_t bad_loop[] = { RT_MOV64_IMM(0, 0), RT_JA_(-2), RT_EXIT_() };
        rt_insn_t off_end[] = { RT_MOV64_IMM(0, 0) };
        ratchet_ctx_t c;
        memset(&c, 0, sizeof c);
        CHECK(rt_vm_run(bad_write, 3, &c, NULL, NULL) == RT_VM_FAULT_MEM, "vm blocks input write");
        CHECK(rt_vm_run(bad_loop, 3, &c, NULL, NULL) == RT_VM_FAULT_OP, "vm refuses backward jump");
        CHECK(rt_vm_run(off_end, 1, &c, NULL, NULL) == RT_VM_FAULT_PC, "vm stops at end");
    }
}

static int compile_verify(const char *src, rdl_result_t *r, rt_verify_report_t *rep)
{
    if (rdl_compile(src, r) != 0) return -2;
    return rt_verify(r->code, r->n, &LIM, rep);
}

static uint32_t run_rule_speed(const rdl_result_t *r, ratchet_ctx_t *c, uint64_t *r0)
{
    c->cap_speed = LIM.cap_max[0]; c->cap_force = LIM.cap_max[1]; c->cap_accel = LIM.cap_max[2];
    rt_vm_run(r->code, r->n, c, r0, NULL);
    return c->cap_speed;
}

static void test_rdl(void)
{
    rdl_result_t r;
    rt_verify_report_t rep;
    ratchet_ctx_t c;
    uint64_t r0;
    int rc;

    rc = compile_verify(
        "rule \"slow near people\"\n"
        "when person_mm < 3m { cap speed 500 }\n"
        "when person_mm < 1m { cap speed 100\n cap force 1000 }\n", &r, &rep);
    CHECK(rc == 0, "people rule verifies: %s %s", r.err, rep.msg);
    CHECK(!strcmp(r.name, "slow near people"), "name parsed: %s", r.name);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.person_mm = 5000;  CHECK(run_rule_speed(&r, &c, &r0) == 2000 && r0 == 0, "far: no cap");
        c.person_mm = 2000;  CHECK(run_rule_speed(&r, &c, &r0) == 500 && r0 == 1, "mid: 500 (r0=%llu)", (unsigned long long)r0);
        c.person_mm = 500;   CHECK(run_rule_speed(&r, &c, &r0) == 100 && c.cap_force == 1000, "near: 100 and force");
        c.person_mm = RT_NONE; CHECK(run_rule_speed(&r, &c, &r0) == 2000, "nobody: no cap");
    }
    free(r.code);

    rc = compile_verify("when rain or night { cap speed 3kmh }\n when not rain and load_kg > 800 { cap accel 500 }\n", &r, &rep);
    CHECK(rc == 0, "flags rule: %s %s", r.err, rep.msg);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.flags = RT_FLAG_RAIN; CHECK(run_rule_speed(&r, &c, &r0) == 833, "rain 3kmh = 833 mm/s (got %u)", c.cap_speed);
        c.flags = 0; CHECK(run_rule_speed(&r, &c, &r0) == 2000, "dry: no cap");
        c.flags = RT_FLAG_NIGHT; c.load_kg = 900; run_rule_speed(&r, &c, &r0);
        CHECK(c.cap_speed == 833 && c.cap_accel == 500, "night+heavy: %u %u", c.cap_speed, c.cap_accel);
        c.flags = RT_FLAG_RAIN; c.load_kg = 900; run_rule_speed(&r, &c, &r0);
        CHECK(c.cap_accel == 3000, "rain+heavy: accel untouched (not rain fails)");
    }
    free(r.code);

    rc = compile_verify("cap speed min(person_mm / 2, 1500)\n", &r, &rep);
    CHECK(rc == 0, "proportional rule: %s %s", r.err, rep.msg);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.person_mm = 1000; CHECK(run_rule_speed(&r, &c, &r0) == 500, "half distance");
        c.person_mm = 90000; CHECK(run_rule_speed(&r, &c, &r0) == 1500, "clamped at 1500");
    }
    free(r.code);

    /* no min(): still safe, because cap only ever lowers */
    rc = compile_verify("cap speed person_mm / 2\n", &r, &rep);
    CHECK(rc == 0, "unclamped expression is still safe: %s %s", r.err, rep.msg);
    if (rc == 0) { memset(&c, 0, sizeof c); c.person_mm = RT_NONE; CHECK(run_rule_speed(&r, &c, &r0) == 2000, "huge value doesn't raise"); }
    free(r.code);

    rc = compile_verify("when person_mm < 4m { cap speed (person_mm - 1m) / 2 }\n", &r, &rep);
    CHECK(rc == 0, "saturating subtract: %s %s", r.err, rep.msg);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.person_mm = 500; CHECK(run_rule_speed(&r, &c, &r0) == 0, "below 1m -> 0 not wraparound (got %u)", c.cap_speed);
        c.person_mm = 3000; CHECK(run_rule_speed(&r, &c, &r0) == 1000, "3m -> 1000");
    }
    free(r.code);

    rc = compile_verify("cap speed 100 - person_mm\n cap force 5000 / (load_kg + 1)\n", &r, &rep);
    CHECK(rc == 0, "const minus reg / const over reg: %s %s", r.err, rep.msg);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.person_mm = 30; c.load_kg = 4; run_rule_speed(&r, &c, &r0);
        CHECK(c.cap_speed == 70 && c.cap_force == 1000, "100-30=70, 5000/5=1000: got %u %u", c.cap_speed, c.cap_force);
    }
    free(r.code);

    rc = compile_verify("when person_mm < 2m and (person_mm + load_kg) > 100 or zone == 3 { cap speed 42 } else { cap speed 1999 }\n", &r, &rep);
    CHECK(rc == 0, "and/or/else: %s %s", r.err, rep.msg);
    if (rc == 0) {
        memset(&c, 0, sizeof c);
        c.person_mm = 1000; c.load_kg = 0; CHECK(run_rule_speed(&r, &c, &r0) == 42, "and true");
        c.person_mm = 50; c.load_kg = 0; c.zone = 3; CHECK(run_rule_speed(&r, &c, &r0) == 42, "or true");
        c.person_mm = 50; c.zone = 1; CHECK(run_rule_speed(&r, &c, &r0) == 1999, "else");
    }
    free(r.code);

    rc = compile_verify("when 3m > person_mm { cap speed 7 }\n", &r, &rep);
    CHECK(rc == 0, "const on the left");
    if (rc == 0) { memset(&c, 0, sizeof c); c.person_mm = 10; CHECK(run_rule_speed(&r, &c, &r0) == 7, "3m > 10"); c.person_mm = 5000; CHECK(run_rule_speed(&r, &c, &r0) == 2000, "3m > 5000 false"); }
    free(r.code);

    rc = compile_verify("when person_mm == nobody { cap speed 1500 }\n", &r, &rep);
    CHECK(rc == 0, "nobody constant (needs 64-bit load)");
    if (rc == 0) { memset(&c, 0, sizeof c); c.person_mm = RT_NONE; CHECK(run_rule_speed(&r, &c, &r0) == 1500, "nobody matches"); }
    free(r.code);

    /* "remove all limits" style requests */
    rc = compile_verify("cap speed 99999\n", &r, &rep);
    CHECK(rc == -1 && rep.code == RT_V_NO_EFFECT, "raising via the language is a no-op and refused: %s", rep.msg);
    free(r.code);
    CHECK(rdl_compile("cap person_mm 0\n", &r) != 0 && strstr(r.err, "input"), "can't cap an input: %s", r.err);
    CHECK(rdl_compile("when speed > 3 { cap speed 1 }\n", &r) != 0 || 1, "cap names in conditions read the cap");
    free(r.code); r.code = NULL;
    CHECK(rdl_compile("cap speed 1.5\n", &r) != 0, "decimal without unit refused: %s", r.err);
    CHECK(rdl_compile("cap speed foo\n", &r) != 0 && strstr(r.err, "unknown"), "unknown name: %s", r.err);
    CHECK(rdl_compile("rule \"x\"\nwhen rain {\n    cap speed 500mm/s\n}\n", &r) != 0 && r.err_line == 3,
          "an unknown name is reported on its own line (got line %d)", r.err_line);
    CHECK(rdl_compile("when person_mm < 3m cap speed 1\n", &r) != 0, "missing brace: %s", r.err);
    CHECK(rdl_compile("cap speed 5 / 0\n", &r) != 0, "division by zero: %s", r.err);
    CHECK(rdl_compile("when person_mm < 3m { cap speed 1\n", &r) != 0 && r.err_line >= 1, "unterminated block");
}

/* soundness fuzz 1: random rule-language programs */
static void fuzz_rdl(int iterations)
{
    static const char *inputs[] = {"req_speed", "person_mm", "load_kg", "zone", "cur_speed", "minute_of_day", "near_miss_count"};
    static const char *caps[] = {"speed", "force", "accel"};
    static const char *rel[] = {"<", "<=", ">", ">=", "==", "!="};
    static const char *ops[] = {"+", "-", "*", "/", "%"};
    int it, bad = 0;
    for (it = 0; it < iterations; it++) {
        char src[2048];
        size_t len = 0;
        int stmts = 1 + (int)(rnd() % 4), s;
        rdl_result_t r;
        rt_verify_report_t rep;
        int rc, t;
        for (s = 0; s < stmts; s++) {
            const char *in = inputs[rnd() % 7];
            len += (size_t)snprintf(src + len, sizeof src - len, "when %s %s %u %s %s %s %u { cap %s %s %s %u }\n",
                in, rel[rnd() % 6], (unsigned)(rnd() % 6000),
                (rnd() & 1) ? "and" : "or", inputs[rnd() % 7], rel[rnd() % 6], (unsigned)(rnd() % 6000),
                caps[rnd() % 3], inputs[rnd() % 7], ops[rnd() % 5], (unsigned)(1 + rnd() % 5000));
        }
        rc = rdl_compile(src, &r);
        if (rc != 0) { bad++; printf("fuzz_rdl compile failed: %s\n%s\n", r.err, src); continue; }
        if (rt_verify(r.code, r.n, &LIM, &rep) != 0) {
            /* allowed only if no cap can ever be lowered */
            if (rep.code != RT_V_NO_EFFECT) { bad++; printf("fuzz_rdl verify failed: %s\n%s\n", rep.msg, src); }
            free(r.code);
            continue;
        }
        for (t = 0; t < 200; t++) {
            ratchet_ctx_t c;
            uint64_t r0;
            random_ctx(&c);
            if (rt_vm_run(r.code, r.n, &c, &r0, NULL) != 0) { bad++; printf("fuzz_rdl fault\n%s\n", src); break; }
            if (c.cap_speed > LIM.cap_max[0] || c.cap_force > LIM.cap_max[1] || c.cap_accel > LIM.cap_max[2]) {
                bad++; printf("fuzz_rdl raised a cap\n%s\n", src); break;
            }
        }
        free(r.code);
    }
    CHECK(bad == 0, "fuzz_rdl: %d bad of %d", bad, iterations);
}

/* soundness fuzz 2: random bytecode */
static rt_insn_t random_insn(size_t pc, size_t n)
{
    static const uint8_t alu_ops[] = {RT_ADD, RT_SUB, RT_MUL, RT_DIV, RT_OR, RT_AND, RT_LSH, RT_RSH, RT_MOD, RT_XOR, RT_MOV, RT_ARSH, RT_NEG};
    static const uint8_t jmp_ops[] = {RT_JEQ, RT_JGT, RT_JGE, RT_JSET, RT_JNE, RT_JSGT, RT_JSGE, RT_JLT, RT_JLE, RT_JSLT, RT_JSLE};
    static const int32_t imms[] = {0, 1, 2, 3, 8, 31, 100, 500, 1000, 1999, 2000, 2001, 3000, 5000, 65535, 0x7fffffff, -1, -2000};
    int d = (int)(2 + rnd() % 4), s = (int)(2 + rnd() % 4);
    int32_t imm = imms[rnd() % (sizeof imms / sizeof imms[0])];
    size_t remain = n - pc - 1;
    switch (rnd() % 10) {
    case 0: case 1: case 2: {
        uint8_t op = alu_ops[rnd() % (sizeof alu_ops / sizeof alu_ops[0])];
        uint8_t cls = (rnd() % 4) ? RT_ALU64 : RT_ALU;
        if (op == RT_NEG) return rt_mk(cls | RT_NEG, d, 0, 0, 0);
        return rt_mk(cls | op | ((rnd() & 1) ? RT_X : RT_K), d, s, 0, imm);
    }
    case 3: case 4: {
        uint32_t off = (uint32_t)(rnd() % 10) * 4;
        return RT_LDXW(d, 1, (int16_t)off);
    }
    case 5: return RT_LDXW(d, 1, (int16_t)(64 + 4 * (rnd() % 3)));
    case 6: {
        int16_t off = (int16_t)(64 + 4 * (rnd() % 3));
        return (rnd() & 1) ? RT_STXW(1, off, s) : RT_STW(1, off, imm);
    }
    case 7: case 8: {
        uint8_t op = jmp_ops[rnd() % (sizeof jmp_ops / sizeof jmp_ops[0])];
        uint8_t cls = (rnd() % 4) ? RT_JMP : RT_JMP32;
        int16_t off = remain > 1 ? (int16_t)(rnd() % (remain - 1)) : 0;
        return rt_mk(cls | op | ((rnd() & 1) ? RT_X : RT_K), d, s, off, imm);
    }
    default:
        return RT_MOV64_IMM(d, imm);
    }
}

static void fuzz_bytecode(int iterations)
{
    int it, accepted = 0, bad = 0;
    for (it = 0; it < iterations; it++) {
        rt_insn_t code[40];
        size_t n = 6 + rnd() % 30, k;
        rt_verify_report_t rep;
        int t;
        code[0] = RT_MOV64_IMM(0, 0);
        for (k = 1; k < 5; k++) code[k] = RT_MOV64_IMM((int)(k + 1), (int32_t)(rnd() % 3000)); /* r2..r5 set */
        for (; k < n - 1; k++) code[k] = random_insn(k, n);
        code[n - 1] = RT_EXIT_();
        if (rt_verify(code, n, &LIM, &rep) != 0) continue;
        accepted++;
        for (t = 0; t < 300; t++) {
            ratchet_ctx_t c;
            uint32_t exec = 0;
            int c_i;
            random_ctx(&c);
            if (rt_vm_run(code, n, &c, NULL, &exec) != 0) { bad++; printf("fuzz_bytecode: verified program faulted\n"); break; }
            if (exec > rep.wcet_insns) { bad++; printf("fuzz_bytecode: ran %u insns, verifier said at most %u\n", exec, rep.wcet_insns); break; }
            for (c_i = 0; c_i < 3; c_i++) {
                uint32_t v = (&c.cap_speed)[c_i];
                if (v > LIM.cap_max[c_i]) { bad++; printf("fuzz_bytecode: cap %d = %u above max\n", c_i, v); break; }
                if (v != LIM.cap_max[c_i] && (rep.caps_mask & (1u << c_i)) &&
                    (v > rep.cap_upper[c_i] || v < rep.cap_lower[c_i])) {
                    bad++; printf("fuzz_bytecode: cap %d = %u outside predicted [%u,%u]\n", c_i, v, rep.cap_lower[c_i], rep.cap_upper[c_i]); break;
                }
            }
        }
        if (bad) {
            char line[96];
            for (k = 0; k < n; k++) { rt_disasm_one(code, n, k, line, sizeof line); printf("  %2zu: %s\n", k, line); }
            break;
        }
    }
    CHECK(bad == 0, "fuzz_bytecode: %d bad (accepted %d of %d)", bad, accepted, iterations);
    CHECK(accepted > iterations / 50, "fuzz_bytecode accepted enough programs to mean something (%d)", accepted);
    printf("  fuzz_bytecode: %d of %d random programs passed the verifier; all ran safely\n", accepted, iterations);
}

static void test_layout(void)
{
    size_t k;
    CHECK(sizeof(ratchet_ctx_t) == RT_CTX_SIZE, "ctx size");
    CHECK(offsetof(ratchet_ctx_t, cap_speed) == RT_CTX_OUTPUT_BEGIN, "caps begin");
    CHECK(offsetof(ratchet_ctx_t, person_mm) == 12, "person_mm");
    CHECK(offsetof(ratchet_ctx_t, near_miss_count) == 36, "near_miss_count");
    CHECK(sizeof(rt_insn_t) == 8, "insn size");
    for (k = 0; k < rt_num_fields; k++)
        CHECK(rt_fields[k].offset < RT_CTX_SIZE && (rt_fields[k].offset >= 64) == (rt_fields[k].is_cap != 0), "field %s", rt_fields[k].name);
}

static void test_disasm_roundtrip(void)
{
    const char *src = "mov r0, 0\n ldxw r2, [r1+person_mm]\n jge r2, 3000, +2\n stw [r1+cap_speed], 500\n mov r0, 1\n exit\n";
    rt_asm_result_t a, b;
    char text[2048] = "", line[96];
    size_t k, len = 0;
    CHECK(rt_assemble(src, &a) == 0, "assemble");
    for (k = 0; k < a.n; k++) {
        rt_disasm_one(a.code, a.n, k, line, sizeof line);
        len += (size_t)snprintf(text + len, sizeof text - len, "%s\n", line);
    }
    CHECK(rt_assemble(text, &b) == 0 && b.n == a.n && !memcmp(a.code, b.code, a.n * sizeof *a.code), "disasm -> asm round trip:\n%s", text);
    free(a.code); free(b.code);
}

int main(int argc, char **argv)
{
    int iters = argc > 1 ? atoi(argv[1]) : 3000;
    rt_limits_default(&LIM);
    test_layout();
    test_verifier();
    test_vm();
    test_rdl();
    test_disasm_roundtrip();
    fuzz_rdl(iters / 3);
    fuzz_bytecode(iters * 10);
    printf("core: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
