/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchetd - the safety gate daemon. It sits between whoever commands the
 * machine and the motor driver, and runs every loaded rule on every tick.
 */
#include "ratchet/server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __QNX__
#define DEFAULT_LISTEN "/dev/ratchet"
#define DEFAULT_MOTOR  "/dev/motor0"
#define DEFAULT_STATE  "/data/ratchet"
#else
#define DEFAULT_LISTEN "/tmp/ratchet.sock"
#define DEFAULT_MOTOR  "/tmp/ratchet-motor.sock"
#define DEFAULT_STATE  "./ratchet-state"
#endif

static void usage(void)
{
    fprintf(stderr,
        "usage: ratchetd [options]\n"
        "  --machine ID            machine name (default excavator-1)\n"
        "  --state DIR             where accepted rules are kept (default " DEFAULT_STATE ")\n"
        "  --listen PATH           request endpoint (default " DEFAULT_LISTEN ")\n"
        "  --motor PATH|inproc     drive endpoint (default " DEFAULT_MOTOR ")\n"
        "  --supervisor-key FILE   public key allowed to approve removals\n"
        "  --tick-hz N             control rate (default 100)\n"
        "  --priority N            QNX only: SCHED_FIFO priority (default 40)\n"
        "  --max-speed N --max-force N --max-accel N   factory maximums\n"
        "  --near-miss-mm N --near-miss-speed N         near-miss trigger\n"
        "  --cmd-timeout-ms N --sense-timeout-ms N      fail-safe timeouts (sense: 0 = off)\n"
        "  -v                      log every request\n");
}

static int read_key(const char *file, uint8_t pk[32])
{
    char buf[200];
    size_t n;
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
    return rt_unhex(pk, 32, buf);
}

int main(int argc, char **argv)
{
    static rt_gate_t g; /* large: keep it off the stack */
    rt_limits_t lim;
    rt_motor_if_t mi;
    rt_server_cfg_t cfg = {DEFAULT_LISTEN, 100, 40, 0, NULL};
    const char *machine = "excavator-1", *state = DEFAULT_STATE, *motor = DEFAULT_MOTOR, *keyfile = NULL;
    uint8_t pk[32];
    long nm_mm = -1, nm_speed = -1, cmd_to = -1, sense_to = -1;
    int k, rc;

    cfg.argv = argv;
    rt_limits_default(&lim);
    for (k = 1; k < argc; k++) {
        const char *a = argv[k], *v = k + 1 < argc ? argv[k + 1] : NULL;
#define ARG(name) (!strcmp(a, name) && v && (++k))
        if (ARG("--machine")) machine = v;
        else if (ARG("--state")) state = v;
        else if (ARG("--listen")) cfg.listen_path = v;
        else if (ARG("--motor")) motor = v;
        else if (ARG("--supervisor-key")) keyfile = v;
        else if (ARG("--tick-hz")) cfg.tick_hz = (uint32_t)atoi(v);
        else if (ARG("--priority")) cfg.priority = atoi(v);
        else if (ARG("--max-speed")) lim.cap_max[RT_CAP_SPEED] = (uint32_t)atoi(v);
        else if (ARG("--max-force")) lim.cap_max[RT_CAP_FORCE] = (uint32_t)atoi(v);
        else if (ARG("--max-accel")) lim.cap_max[RT_CAP_ACCEL] = (uint32_t)atoi(v);
        else if (ARG("--near-miss-mm")) nm_mm = atol(v);
        else if (ARG("--near-miss-speed")) nm_speed = atol(v);
        else if (ARG("--cmd-timeout-ms")) cmd_to = atol(v);
        else if (ARG("--sense-timeout-ms")) sense_to = atol(v);
        else if (!strcmp(a, "-v")) cfg.verbose = 1;
        else { usage(); return 2; }
#undef ARG
    }
    if (cfg.tick_hz < 10 || cfg.tick_hz > 2000) { fprintf(stderr, "tick rate must be 10..2000 Hz\n"); return 2; }
    if (keyfile && read_key(keyfile, pk)) { fprintf(stderr, "could not read a 64-hex-digit public key from %s\n", keyfile); return 2; }
    if (!keyfile) fprintf(stderr, "ratchetd: no --supervisor-key, so rules can be added but never removed\n");

    rt_gate_init(&g, &lim, machine, state, keyfile ? pk : NULL);
    if (nm_mm >= 0) g.near_miss_mm = (uint32_t)nm_mm;
    if (nm_speed >= 0) g.near_miss_speed = (uint32_t)nm_speed;
    if (cmd_to > 0) g.cmd_timeout_ms = (uint32_t)cmd_to;
    if (sense_to >= 0) g.sense_timeout_ms = (uint32_t)sense_to;

    if (!strcmp(motor, "inproc")) rc = rt_motor_open_inproc(&mi, 200);
#ifdef __QNX__
    else rc = rt_motor_open_qnx(&mi, motor);
#else
    else rc = rt_motor_open_sock(&mi, motor);
#endif
    if (rc) { fprintf(stderr, "ratchetd: cannot set up the drive link to %s\n", motor); return 1; }

    fprintf(stderr, "ratchetd: %d rule(s) restored from %s\n", rt_gate_count(&g), state);
    rc = rt_server_run(&g, &mi, &cfg);
    mi.close(mi.impl);
    rt_gate_free(&g);
    return rc;
}
