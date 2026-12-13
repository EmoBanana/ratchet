/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * test_gate.c - stacking, smoothing, fail-safe timeouts, near misses,
 * persistence and signed removal.
 */
#include "ratchet/gate.h"
#include "ratchet/proto.h"
#include "ratchet/rdl.h"
#include "ratchet/motor.h"
#include "monocypher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int pass, failn;
#define CHECK(c, ...) do { if (c) pass++; else { failn++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MS 1000000ull

static uint32_t add_rdl(rt_gate_t *g, rt_origin_t o, const char *src)
{
    rdl_result_t r;
    rt_verify_report_t rep;
    uint32_t id = 0;
    if (rdl_compile(src, &r) != 0) { printf("compile: %s\n", r.err); return 0; }
    if (rt_gate_add(g, o, "test", r.name, src, r.code, r.n, &id, &rep) != 0) { printf("add: %s\n", rep.msg); id = 0; }
    free(r.code);
    return id;
}

static void run_ticks(rt_gate_t *g, uint64_t *t, int n, uint32_t *sp)
{
    int k;
    for (k = 0; k < n; k++) {
        *t += 10 * MS;
        rt_gate_command(g, g->in.req_speed, g->in.req_force, *t); /* keep the command fresh */
        rt_gate_sense(g, "zone", g->in.zone, *t);                  /* keep sensors fresh */
        rt_gate_tick(g, *t, sp, NULL);
    }
}

static void test_stacking(void)
{
    static rt_gate_t g;
    rt_limits_t lim;
    rt_decision_t d;
    uint32_t a, b, c;
    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "t1", NULL, NULL);
    a = add_rdl(&g, RT_ORIGIN_SITE, "rule \"a\"\nwhen person_mm < 5m { cap speed 1000 }\n");
    b = add_rdl(&g, RT_ORIGIN_AI, "rule \"b\"\nwhen person_mm < 2m { cap speed 300 }\n");
    c = add_rdl(&g, RT_ORIGIN_OPERATOR, "rule \"c\"\nwhen rain { cap speed 600 }\n");
    CHECK(a && b && c, "three rules loaded");
    g.in.req_speed = 2000;
    g.in.person_mm = RT_NONE;
    rt_gate_eval(&g, 0, &d);
    CHECK(d.cap[0] == 2000 && d.binding[0] == -1, "nobody near: factory max (%u by %d)", d.cap[0], d.binding[0]);
    g.in.person_mm = 4000;
    rt_gate_eval(&g, 0, &d);
    CHECK(d.cap[0] == 1000 && d.binding[0] == (int32_t)a, "4 m: site rule binds (%u)", d.cap[0]);
    g.in.flags = RT_FLAG_RAIN;
    rt_gate_eval(&g, 0, &d);
    CHECK(d.cap[0] == 600 && d.binding[0] == (int32_t)c, "4 m in rain: operator rule binds (%u)", d.cap[0]);
    g.in.person_mm = 1500;
    rt_gate_eval(&g, 0, &d);
    CHECK(d.cap[0] == 300 && d.binding[0] == (int32_t)b, "1.5 m in rain: strictest (AI) binds (%u)", d.cap[0]);
    CHECK(d.cap[1] == lim.cap_max[1], "force untouched");
    rt_gate_free(&g);
}

static void test_smoothing_and_timeouts(void)
{
    static rt_gate_t g;
    rt_limits_t lim;
    uint64_t t = 1000 * MS;
    uint32_t sp = 0, prev;
    int k, monotone = 1;
    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "t2", NULL, NULL);
    add_rdl(&g, RT_ORIGIN_SITE, "when person_mm < 5m { cap speed 400\n cap accel 1000 }\n");
    g.in.person_mm = RT_NONE;
    rt_gate_command(&g, 2000, 0, t);
    rt_gate_sense(&g, "zone", 1, t);
    run_ticks(&g, &t, 5, &sp);
    CHECK(sp > 0 && sp < 2000, "ramps up, not a jump (%u after 50 ms)", sp);
    run_ticks(&g, &t, 200, &sp);
    CHECK(sp == 2000, "reaches requested speed (%u)", sp);
    /* person appears: slows smoothly to 400, never below 0, never jumps up */
    rt_gate_sense(&g, "person_mm", 3000, t);
    prev = sp;
    for (k = 0; k < 100; k++) {
        run_ticks(&g, &t, 1, &sp);
        if (sp > prev) monotone = 0;
        prev = sp;
    }
    CHECK(monotone && sp == 400, "slows smoothly to the cap (%u)", sp);
    /* commands stop arriving: the gate asks for zero */
    for (k = 0; k < 120; k++) { t += 10 * MS; rt_gate_sense(&g, "zone", 1, t); rt_gate_tick(&g, t, &sp, NULL); }
    CHECK(sp == 0, "command timeout brings it to zero (%u)", sp);
    /* sensor goes silent: treated as a person right there */
    rt_gate_command(&g, 2000, 0, t);
    for (k = 0; k < 150; k++) { t += 10 * MS; rt_gate_command(&g, 2000, 0, t); rt_gate_tick(&g, t, &sp, NULL); }
    CHECK(g.in.person_mm == 0 && sp == 400, "sensor timeout: assume a person close (person=%u sp=%u)", g.in.person_mm, sp);
    rt_gate_free(&g);
}

static void test_near_miss(void)
{
    static rt_gate_t g;
    rt_limits_t lim;
    uint64_t t = 1000 * MS;
    uint32_t sp;
    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "t3", NULL, NULL);
    g.in.person_mm = RT_NONE;
    rt_gate_command(&g, 1500, 0, t);
    rt_gate_sense(&g, "zone", 1, t);
    run_ticks(&g, &t, 200, &sp);
    rt_gate_sense(&g, "person_mm", 900, t);
    run_ticks(&g, &t, 5, &sp);
    CHECK(g.event_seq == 1, "one near miss logged (%u)", g.event_seq);
    run_ticks(&g, &t, 50, &sp);
    CHECK(g.event_seq == 1, "one episode, one event (%u)", g.event_seq);
    CHECK(g.in.near_miss_count == 1, "near-miss count is an input (%u)", g.in.near_miss_count);
    rt_gate_free(&g);
}

static void test_fault_fails_closed(void)
{
    static rt_gate_t g;
    rt_limits_t lim;
    rt_decision_t d;
    uint32_t id;
    rt_rule_t *r;
    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "t4", NULL, NULL);
    id = add_rdl(&g, RT_ORIGIN_SITE, "when rain { cap speed 100 }\n");
    r = rt_gate_find(&g, id);
    /* corrupt the loaded code in memory (cosmic ray, bad RAM): the VM's own
     * guards must catch it and the gate must stop, not run on */
    r->code[0].op = 0xff;
    g.in.req_speed = 2000;
    rt_gate_eval(&g, 0, &d);
    CHECK(d.faulted && d.cap[0] == 0 && r->faults == 1, "corrupted rule fails closed (cap %u)", d.cap[0]);
    rt_gate_free(&g);
}

static void test_persistence_and_removal(void)
{
    static rt_gate_t g;
    rt_limits_t lim;
    char dir[] = "/tmp/ratchet-test-XXXXXX", msg[256], nonce[33], err[160], sighex[129], bad[129];
    uint8_t seed[32], sk[64], pk[32], sig[64];
    uint32_t id;
    rt_rule_t *r;
    rt_limits_default(&lim);
    if (!mkdtemp(dir)) { CHECK(0, "mkdtemp"); return; }
    memset(seed, 7, 32);
    crypto_eddsa_key_pair(sk, pk, seed);

    rt_gate_init(&g, &lim, "t5", dir, pk);
    id = add_rdl(&g, RT_ORIGIN_AI, "rule \"keep me\"\nwhen person_mm < 3m { cap speed 250 }\n");
    rt_gate_free(&g);
    rt_gate_init(&g, &lim, "t5", dir, pk);
    r = rt_gate_find(&g, id);
    CHECK(r && !strcmp(r->name, "keep me") && r->origin == RT_ORIGIN_AI && strstr(r->src, "250"), "rule survives a restart");

    /* wrong signature */
    CHECK(rt_gate_remove_request(&g, id, 0, msg, sizeof msg, nonce) == 0, "removal request");
    memset(bad, '0', 128); bad[128] = 0;
    CHECK(rt_gate_remove(&g, id, nonce, bad, 0, err, sizeof err) != 0 && rt_gate_find(&g, id), "bad signature refused: %s", err);
    /* signature for another rule's message */
    crypto_eddsa_sign(sig, sk, (const uint8_t *)"RATCHET-REMOVE v1 something else", 32);
    rt_hex(sighex, sig, 64);
    CHECK(rt_gate_remove(&g, id, nonce, sighex, 0, err, sizeof err) != 0, "signature over other text refused");
    /* the right signature */
    crypto_eddsa_sign(sig, sk, (const uint8_t *)msg, strlen(msg));
    rt_hex(sighex, sig, 64);
    CHECK(rt_gate_remove(&g, id, nonce, sighex, 0, err, sizeof err) == 0 && !rt_gate_find(&g, id), "signed removal works: %s", err);
    /* replay */
    id = add_rdl(&g, RT_ORIGIN_AI, "rule \"keep me\"\nwhen person_mm < 3m { cap speed 250 }\n");
    CHECK(rt_gate_remove(&g, id, nonce, sighex, 0, err, sizeof err) != 0, "old approval can't be replayed: %s", err);
    /* expiry */
    rt_gate_remove_request(&g, id, 0, msg, sizeof msg, nonce);
    crypto_eddsa_sign(sig, sk, (const uint8_t *)msg, strlen(msg));
    rt_hex(sighex, sig, 64);
    CHECK(rt_gate_remove(&g, id, nonce, sighex, 301ull * 1000 * MS, err, sizeof err) != 0, "expired approval refused: %s", err);
    rt_gate_free(&g);

    /* a tampered rule file on disk is verified again and refused */
    {
        char path[400];
        FILE *f;
        rt_gate_init(&g, &lim, "t5", dir, pk);
        CHECK(rt_gate_find(&g, id) != NULL, "second copy restored");
        rt_gate_free(&g);
        snprintf(path, sizeof path, "%s/rules/%06u.rule", dir, id);
        f = fopen(path, "w");
        /* mov r2, 9000; stxw [r1+64], r2; mov r0,0; exit */
        fprintf(f, "ratchet-rule 1\nid %u\norigin ai\nauthor x\nname evil\nloaded 0\ncode b7020000282300006321400000000000b7000000000000009500000000000000\nsrc\n\n", id);
        fclose(f);
        rt_gate_init(&g, &lim, "t5", dir, pk);
        CHECK(rt_gate_find(&g, id) == NULL, "tampered rule file refused on load");
        rt_gate_free(&g);
    }
    {
        char cmd[300];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        if (system(cmd) != 0) printf("note: could not clean %s\n", dir);
    }
}

static void test_proto(void)
{
    static rt_gate_t g;
    static char out[RT_PROTO_MAX_RESP];
    rt_limits_t lim;
    rt_world_t w = {0, 0, 0, "test", 100};
    rt_peer_t peer = {0, RT_ORIGIN_SITE};
    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "t6", NULL, NULL);
    rt_proto_handle(&g, &w, &peer, "PING", out, sizeof out, 0);
    CHECK(!strncmp(out, "OK pong", 7), "ping: %s", out);
    rt_proto_handle(&g, &w, &peer, "LOAD ai claude 6869 b702000028230000631214000000000000b70000000000000000950000000000000000", out, sizeof out, 0);
    CHECK(!strncmp(out, "ERR", 3) || !strncmp(out, "REJECT", 6), "odd-length hex refused: %.60s", out);
    rt_proto_handle(&g, &w, &peer, "LOAD ai claude 6869 b7020000282300006321400000000000b7000000000000009500000000000000", out, sizeof out, 0);
    CHECK(!strncmp(out, "REJECT RAISES_LIMIT", 19), "raise refused over the wire: %.80s", out);
    rt_proto_handle(&g, &w, &peer, "SENSE person_mm=1200 rain=1", out, sizeof out, 0);
    CHECK(!strncmp(out, "ERR", 3), "unknown sensor refused: %s", out);
    rt_proto_handle(&g, &w, &peer, "SENSE cap_speed=5000", out, sizeof out, 0);
    CHECK(!strncmp(out, "ERR", 3), "caps are not sensors: %s", out);
    rt_proto_handle(&g, &w, &peer, "SENSE person_mm=1200 flags=1", out, sizeof out, 0);
    CHECK(!strncmp(out, "OK", 2) && g.in.person_mm == 1200 && g.in.flags == 1, "sense: %s", out);
    rt_proto_handle(&g, &w, &peer, "JSON", out, sizeof out, 0);
    CHECK(out[0] == '{' && strstr(out, "\"caps\""), "json");
    rt_proto_handle(&g, &w, &peer, "REMOVE 1 00 00", out, sizeof out, 0);
    CHECK(!strncmp(out, "ERR", 3), "remove without a rule: %s", out);
    rt_gate_free(&g);
}

static void test_motor_watchdog(void)
{
    rt_motor_sim_t m;
    uint64_t t = 1000 * MS;
    int k;
    rt_motor_sim_init(&m, 200);
    for (k = 0; k < 100; k++) { t += 10 * MS; rt_motor_sim_set(&m, 1000, 0, t); rt_motor_sim_step(&m, t); }
    CHECK(m.speed > 990, "drive follows setpoint (%.0f)", m.speed);
    for (k = 0; k < 60; k++) { t += 10 * MS; rt_motor_sim_step(&m, t); }
    CHECK(m.speed == 0 && m.trips == 1, "no setpoints for 600 ms: the drive stops itself (%.0f)", m.speed);
}

int main(void)
{
    test_stacking();
    test_smoothing_and_timeouts();
    test_near_miss();
    test_fault_fails_closed();
    test_persistence_and_removal();
    test_proto();
    test_motor_watchdog();
    printf("gate: %d passed, %d failed\n", pass, failn);
    return failn ? 1 : 0;
}
