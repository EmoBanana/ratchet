/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchet-bench - how long our own rule checks take on this machine.
 * Loads rule files, runs the whole stack of rules many times with changing
 * inputs, and prints the time per check. It measures Ratchet's code only
 * and makes no comparison with any other system.
 *
 *   ratchet-bench [-n COUNT] FILE.rdl ...
 */
#include "ratchet/gate.h"
#include "ratchet/rdl.h"
#include "ratchet/vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __QNX__
#include <sched.h>
#include <pthread.h>
#endif

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = 0;
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    static rt_gate_t g;
    rt_limits_t lim;
    uint32_t count = 200000, k, *samples, seed = 12345;
    int a, loaded = 0;
    uint64_t total_wcet = 0;
    rt_decision_t d;

    rt_limits_default(&lim);
    rt_gate_init(&g, &lim, "bench", NULL, NULL);
    for (a = 1; a < argc; a++) {
        rdl_result_t r;
        rt_verify_report_t rep;
        char *src;
        if (!strcmp(argv[a], "-n") && a + 1 < argc) { count = (uint32_t)atoi(argv[++a]); continue; }
        src = slurp(argv[a]);
        if (!src) { perror(argv[a]); continue; }
        if (rdl_compile(src, &r) == 0) {
            if (rt_gate_add(&g, RT_ORIGIN_SITE, "bench", r.name, NULL, r.code, r.n, NULL, &rep) == 0) {
                loaded++;
                total_wcet += rep.wcet_insns;
            } else {
                printf("skipped %s: %s\n", argv[a], rep.msg);
            }
            free(r.code);
        } else {
            printf("skipped %s: line %d: %s\n", argv[a], r.err_line, r.err);
        }
        free(src);
    }
    if (count < 1000) count = 1000;
    samples = malloc(count * sizeof *samples);
    if (!samples) return 1;
#ifdef __QNX__
    {
        struct sched_param sp = { .sched_priority = 40 };
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != 0)
            printf("note: could not raise priority (run as root for SCHED_FIFO numbers)\n");
    }
#endif
    /* warm up, then measure */
    for (k = 0; k < count + 10000; k++) {
        seed = seed * 1103515245u + 12345u;
        g.in.person_mm = (seed >> 8) % 12000;
        g.in.load_kg = (seed >> 4) % 1500;
        g.in.flags = (seed >> 20) & 3;
        g.in.operator_level = (seed >> 22) % 3;
        g.in.near_miss_count = (seed >> 25) & 1;
        g.in.req_speed = 2000;
        rt_gate_eval(&g, 0, &d);
        if (k >= 10000) samples[k - 10000] = d.eval_ns;
    }
    qsort(samples, count, sizeof *samples, cmp_u32);
    printf("Ratchet rule check timing (this machine, our code only)\n");
    printf("  rules loaded           : %d (worst case %llu instructions per check in total)\n", loaded, (unsigned long long)total_wcet);
    printf("  checks measured        : %u\n", count);
    printf("  per check, all rules   : min %.2f us  median %.2f us  p99 %.2f us  p99.9 %.2f us  max %.2f us\n",
           samples[0] / 1000.0, samples[count / 2] / 1000.0, samples[(uint64_t)count * 99 / 100] / 1000.0,
           samples[(uint64_t)count * 999 / 1000] / 1000.0, samples[count - 1] / 1000.0);
    printf("  (timer resolution and preemption are included; on QNX run at SCHED_FIFO for steadier tails)\n");
    free(samples);
    rt_gate_free(&g);
    return 0;
}
