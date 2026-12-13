/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * gate.c - rule table, stacking, smoothing, near-miss log, signed removal.
 */
#include "ratchet/gate.h"
#include "ratchet/vm.h"
#include "monocypher.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* copy with truncation, always terminated (truncation is intended) */
static void scopy(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static const char *origin_names[RT_ORIGIN_COUNT] = {"factory", "site", "ai", "operator"};

const char *rt_origin_name(rt_origin_t o) { return (o < RT_ORIGIN_COUNT) ? origin_names[o] : "?"; }

int rt_origin_parse(const char *s, rt_origin_t *o)
{
    int k;
    for (k = 0; k < RT_ORIGIN_COUNT; k++)
        if (!strcmp(s, origin_names[k])) { *o = (rt_origin_t)k; return 0; }
    return -1;
}

void rt_hex(char *out, const uint8_t *in, size_t n)
{
    static const char d[] = "0123456789abcdef";
    size_t k;
    for (k = 0; k < n; k++) { out[2 * k] = d[in[k] >> 4]; out[2 * k + 1] = d[in[k] & 15]; }
    out[2 * n] = 0;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int rt_unhex(uint8_t *out, size_t n, const char *in)
{
    size_t k;
    if (strlen(in) != 2 * n) return -1;
    for (k = 0; k < n; k++) {
        int hi = hexval(in[2 * k]), lo = hexval(in[2 * k + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[k] = (uint8_t)(hi << 4 | lo);
    }
    return 0;
}

void rt_gate_logf(rt_gate_t *g, const char *fmt, ...)
{
    va_list ap;
    char *line = g->log[g->log_seq % RT_MAX_LOG];
    va_start(ap, fmt);
    vsnprintf(line, sizeof g->log[0], fmt, ap);
    va_end(ap);
    g->log_seq++;
}

rt_rule_t *rt_gate_find(rt_gate_t *g, uint32_t id)
{
    int k;
    for (k = 0; k < RT_MAX_RULES; k++)
        if (g->rules[k].used && g->rules[k].id == id) return &g->rules[k];
    return NULL;
}

int rt_gate_count(const rt_gate_t *g)
{
    int k, c = 0;
    for (k = 0; k < RT_MAX_RULES; k++) c += g->rules[k].used;
    return c;
}

/* ---------------- persistence ---------------- */
/* One text file per rule in <state_dir>/rules. On start every file is
 * verified again from scratch: nothing on disk is trusted. */

static int rule_path(const rt_gate_t *g, uint32_t id, char *buf, size_t cap)
{
    int k = snprintf(buf, cap, "%s/rules/%06u.rule", g->state_dir, id);
    return (k > 0 && (size_t)k < cap) ? 0 : -1;
}

static void save_rule(rt_gate_t *g, const rt_rule_t *r)
{
    char path[320], tmp[330];
    char *hex;
    FILE *f;
    if (!g->state_dir[0]) return;
    if (rule_path(g, r->id, path, sizeof path)) return;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    hex = malloc(r->n * 16 + 1);
    if (!hex) return;
    rt_hex(hex, (const uint8_t *)r->code, r->n * sizeof(rt_insn_t));
    f = fopen(tmp, "w");
    if (!f) { free(hex); rt_gate_logf(g, "could not save rule %u: %s", r->id, strerror(errno)); return; }
    fprintf(f, "ratchet-rule 1\nid %u\norigin %s\nauthor %s\nname %s\nloaded %lld\ncode %s\nsrc\n%s\n",
            r->id, rt_origin_name(r->origin), r->author, r->name, (long long)r->loaded_unix, hex, r->src);
    free(hex);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    rename(tmp, path);
}

static void save_next_id(rt_gate_t *g)
{
    char path[300];
    FILE *f;
    if (!g->state_dir[0]) return;
    snprintf(path, sizeof path, "%s/next_id", g->state_dir);
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%u\n", g->next_id);
    fclose(f);
}

static void chomp(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0; }

static int install(rt_gate_t *g, uint32_t id, rt_origin_t origin, const char *author, const char *name,
                   const char *src, const rt_insn_t *code, size_t n, int64_t loaded, rt_verify_report_t *rep);

static void load_saved(rt_gate_t *g)
{
    char dirpath[300];
    DIR *d;
    struct dirent *e;
    FILE *f;
    snprintf(dirpath, sizeof dirpath, "%s/next_id", g->state_dir);
    if ((f = fopen(dirpath, "r"))) { unsigned v; if (fscanf(f, "%u", &v) == 1 && v > g->next_id) g->next_id = v; fclose(f); }
    snprintf(dirpath, sizeof dirpath, "%s/rules", g->state_dir);
    d = opendir(dirpath);
    if (!d) return;
    while ((e = readdir(d))) {
        char path[600], line[4096], author[32] = "", name[64] = "", src[RT_SRC_MAX] = "", *hex = NULL;
        unsigned id = 0;
        long long loaded = 0;
        rt_origin_t origin = RT_ORIGIN_SITE;
        size_t len = strlen(e->d_name), srclen = 0;
        int in_src = 0;
        if (len < 6 || strcmp(e->d_name + len - 5, ".rule")) continue;
        snprintf(path, sizeof path, "%s/%s", dirpath, e->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        while (fgets(line, sizeof line, f)) {
            if (in_src) {
                size_t l = strlen(line);
                if (srclen + l < sizeof src) { memcpy(src + srclen, line, l + 1); srclen += l; }
                continue;
            }
            chomp(line);
            if (!strncmp(line, "id ", 3)) id = (unsigned)strtoul(line + 3, NULL, 10);
            else if (!strncmp(line, "origin ", 7)) rt_origin_parse(line + 7, &origin);
            else if (!strncmp(line, "author ", 7)) scopy(author, sizeof author, line + 7);
            else if (!strncmp(line, "name ", 5)) scopy(name, sizeof name, line + 5);
            else if (!strncmp(line, "loaded ", 7)) loaded = strtoll(line + 7, NULL, 10);
            else if (!strncmp(line, "code ", 5)) {
                /* the hex line can be long: re-read it with a growing buffer */
                free(hex);
                hex = strdup(line + 5);
                while (hex && strlen(line) == sizeof line - 1 && fgets(line, sizeof line, f)) {
                    char *nh;
                    chomp(line);
                    nh = realloc(hex, strlen(hex) + strlen(line) + 1);
                    if (!nh) break;
                    hex = nh;
                    strcat(hex, line);
                }
            } else if (!strcmp(line, "src")) in_src = 1;
        }
        fclose(f);
        if (srclen && src[srclen - 1] == '\n') src[srclen - 1] = 0;
        if (hex && id) {
            size_t bytes = strlen(hex) / 2;
            rt_insn_t *code = malloc(bytes ? bytes : 1);
            rt_verify_report_t rep;
            if (code && bytes % sizeof(rt_insn_t) == 0 && rt_unhex((uint8_t *)code, bytes, hex) == 0) {
                if (install(g, id, origin, author, name, src, code, bytes / sizeof(rt_insn_t), loaded, &rep) == 0)
                    rt_gate_logf(g, "restored rule %u \"%s\" from disk (re-verified)", id, name);
                else
                    rt_gate_logf(g, "refused saved rule %u: %s", id, rep.msg);
            } else {
                rt_gate_logf(g, "saved rule file %s is damaged; ignored", e->d_name);
            }
            free(code);
            if (id >= g->next_id) g->next_id = id + 1;
        }
        free(hex);
    }
    closedir(d);
}

/* ---------------- setup ---------------- */

int rt_gate_init(rt_gate_t *g, const rt_limits_t *lim, const char *machine_id,
                 const char *state_dir, const uint8_t *pk)
{
    memset(g, 0, sizeof *g);
    g->lim = *lim;
    scopy(g->machine_id, sizeof g->machine_id, machine_id ? machine_id : "machine-1");
    if (state_dir) scopy(g->state_dir, sizeof g->state_dir, state_dir);
    if (pk) { memcpy(g->supervisor_pk, pk, 32); g->have_pk = 1; }
    g->next_id = 1;
    g->cmd_timeout_ms = 500;
    g->sense_timeout_ms = 1000;
    g->decel_max = 4000;
    g->near_miss_mm = 1500;
    g->near_miss_speed = 400;
    g->eval_ns_min = UINT32_MAX;
    g->in.person_mm = RT_NONE;
    g->in.operator_level = 1;
    rt_gate_logf(g, "gate started for %s: factory max speed %u mm/s, force %u N, accel %u mm/s^2",
                 g->machine_id, lim->cap_max[0], lim->cap_max[1], lim->cap_max[2]);
    if (g->state_dir[0]) {
        char p[300];
        mkdir(g->state_dir, 0700);
        snprintf(p, sizeof p, "%s/rules", g->state_dir);
        mkdir(p, 0700);
        load_saved(g);
    }
    return 0;
}

void rt_gate_free(rt_gate_t *g)
{
    int k;
    for (k = 0; k < RT_MAX_RULES; k++) if (g->rules[k].used) free(g->rules[k].code);
    memset(g->rules, 0, sizeof g->rules);
}

static int install(rt_gate_t *g, uint32_t id, rt_origin_t origin, const char *author, const char *name,
                   const char *src, const rt_insn_t *code, size_t n, int64_t loaded, rt_verify_report_t *rep)
{
    int k, slot = -1;
    rt_rule_t *r;
    if (rt_verify(code, n, &g->lim, rep) != 0) return -1;
    for (k = 0; k < RT_MAX_RULES; k++) if (!g->rules[k].used) { slot = k; break; }
    if (slot < 0) {
        rep->code = RT_V_NOMEM;
        snprintf(rep->msg, sizeof rep->msg, "the gate already holds %d rules; a supervisor must retire one first", RT_MAX_RULES);
        return -1;
    }
    r = &g->rules[slot];
    memset(r, 0, sizeof *r);
    r->code = malloc(n * sizeof *code);
    if (!r->code) { rep->code = RT_V_NOMEM; snprintf(rep->msg, sizeof rep->msg, "out of memory"); return -1; }
    memcpy(r->code, code, n * sizeof *code);
    r->n = n;
    r->id = id;
    r->origin = origin;
    scopy(r->author, sizeof r->author, author && *author ? author : "unknown");
    scopy(r->name, sizeof r->name, name && *name ? name : "unnamed rule");
    /* names and authors are shown in logs and files: keep them one line */
    for (k = 0; r->author[k]; k++) if (!isprint((unsigned char)r->author[k])) r->author[k] = '_';
    for (k = 0; r->name[k]; k++) if (!isprint((unsigned char)r->name[k])) r->name[k] = '_';
    scopy(r->src, sizeof r->src, src ? src : "");
    crypto_blake2b(r->hash, 32, (const uint8_t *)code, n * sizeof *code);
    r->wcet_insns = rep->wcet_insns;
    r->caps_mask = rep->caps_mask;
    r->loaded_unix = loaded;
    r->used = 1;
    return 0;
}

int rt_gate_add(rt_gate_t *g, rt_origin_t origin, const char *author, const char *name,
                const char *src, const rt_insn_t *code, size_t n,
                uint32_t *id_out, rt_verify_report_t *rep)
{
    uint32_t id = g->next_id;
    if (install(g, id, origin, author, name, src, code, n, rt_unix_time(), rep) != 0) {
        rt_gate_logf(g, "REJECTED rule \"%s\" from %s (%s): %s", name ? name : "", author ? author : "?",
                     rt_origin_name(origin), rep->msg);
        return -1;
    }
    g->next_id++;
    save_next_id(g);
    save_rule(g, rt_gate_find(g, id));
    rt_gate_logf(g, "loaded rule %u \"%s\" from %s (%s): %u instructions, at most %u per check",
                 id, name ? name : "", author ? author : "?", rt_origin_name(origin), (unsigned)n, rep->wcet_insns);
    if (id_out) *id_out = id;
    return 0;
}

/* ---------------- inputs ---------------- */

int rt_gate_sense(rt_gate_t *g, const char *key, uint32_t value, uint64_t now_ns)
{
    const rt_field_t *f = rt_field_by_name(key);
    if (!f || f->is_cap) return -1;
    if (!strcmp(key, "req_speed") || !strcmp(key, "req_force") || !strcmp(key, "cur_speed")) return -1; /* set by command/motor */
    *(uint32_t *)((uint8_t *)&g->in + f->offset) = value;
    g->last_sense_ns = now_ns;
    return 0;
}

void rt_gate_command(rt_gate_t *g, uint32_t req_speed, uint32_t req_force, uint64_t now_ns)
{
    g->in.req_speed = req_speed;
    g->in.req_force = req_force;
    g->last_cmd_ns = now_ns;
}

/* ---------------- evaluation ---------------- */

void rt_gate_eval(rt_gate_t *g, uint64_t now_ns, rt_decision_t *d)
{
    ratchet_ctx_t ctx;
    uint32_t second[RT_NUM_CAPS];
    uint64_t t0, t1;
    uint32_t ns;
    int k, c;

    memset(d, 0, sizeof *d);
    for (c = 0; c < (int)RT_NUM_CAPS; c++) {
        d->cap[c] = g->lim.cap_max[c];
        second[c] = g->lim.cap_max[c];
        d->binding[c] = -1;
    }
    d->req_speed = g->in.req_speed;
    d->req_force = g->in.req_force;

    t0 = rt_now_ns();
    for (k = 0; k < RT_MAX_RULES; k++) {
        rt_rule_t *r = &g->rules[k];
        uint64_t ret = 0;
        int rc;
        if (!r->used) continue;
        ctx = g->in;
        memset(ctx.reserved_in, 0, sizeof ctx.reserved_in);
        ctx.cap_speed = g->lim.cap_max[0];
        ctx.cap_force = g->lim.cap_max[1];
        ctx.cap_accel = g->lim.cap_max[2];
        ctx.cap_reserved = g->lim.cap_max[3];
        rc = rt_vm_run(r->code, r->n, &ctx, &ret, NULL);
        if (rc != RT_VM_OK) {
            /* cannot happen for a verified rule; if it ever does, stop */
            r->faults++;
            d->faulted = 1;
            ctx.cap_speed = ctx.cap_force = ctx.cap_accel = 0;
        }
        r->last_reason = ret;
        for (c = 0; c < 3; c++) {
            uint32_t v = (&ctx.cap_speed)[c];
            if (v > g->lim.cap_max[c]) v = 0; /* belt and braces: impossible after verify */
            if (v < d->cap[c]) {
                second[c] = d->cap[c];
                d->cap[c] = v;
                d->binding[c] = (int32_t)r->id;
                d->reason[c] = ret;
            } else if (v < second[c]) {
                second[c] = v;
            }
        }
    }
    t1 = rt_now_ns();
    ns = (uint32_t)((t1 - t0) > 0xFFFFFFFFull ? 0xFFFFFFFFu : (t1 - t0));
    d->eval_ns = ns;
    g->evals++;
    g->eval_ns_sum += ns;
    if (ns > g->eval_ns_max) g->eval_ns_max = ns;
    if (ns < g->eval_ns_min) g->eval_ns_min = ns;
    g->hist[ns / 250 >= RT_HIST_BUCKETS ? RT_HIST_BUCKETS - 1 : ns / 250]++;

    /* cost accounting: how much the binding speed rule held the machine back */
    if (g->last_tick_ns && now_ns > g->last_tick_ns && d->binding[RT_CAP_SPEED] >= 0) {
        double dt = (double)(now_ns - g->last_tick_ns) / 1e9;
        rt_rule_t *r = rt_gate_find(g, (uint32_t)d->binding[RT_CAP_SPEED]);
        if (r && dt < 1.0) {
            uint32_t without = second[RT_CAP_SPEED] < d->req_speed ? second[RT_CAP_SPEED] : d->req_speed;
            if (without > d->cap[RT_CAP_SPEED]) {
                r->lost_mm += (double)(without - d->cap[RT_CAP_SPEED]) * dt;
                r->binding_ms[RT_CAP_SPEED] += (uint64_t)(dt * 1000.0);
            }
        }
    }
    for (c = 1; c < 3; c++) {
        if (g->last_tick_ns && now_ns > g->last_tick_ns && d->binding[c] >= 0) {
            rt_rule_t *r = rt_gate_find(g, (uint32_t)d->binding[c]);
            if (r) r->binding_ms[c] += (now_ns - g->last_tick_ns) / 1000000ull;
        }
    }
    g->last = *d;
}

uint32_t rt_gate_p99_ns(const rt_gate_t *g)
{
    uint64_t want, acc = 0;
    int b;
    if (!g->evals) return 0;
    want = (g->evals * 99 + 99) / 100;
    for (b = 0; b < RT_HIST_BUCKETS; b++) {
        acc += g->hist[b];
        if (acc >= want) return (uint32_t)((b + 1) * 250);
    }
    return g->eval_ns_max;
}

void rt_gate_tick(rt_gate_t *g, uint64_t now_ns, uint32_t *speed_out, uint32_t *force_out)
{
    rt_decision_t d;
    double dt, target, accel;
    int k;

    /* fail safe on silence: no command means stop; no sensor news means
     * assume someone is right there */
    if (g->last_cmd_ns && now_ns - g->last_cmd_ns > (uint64_t)g->cmd_timeout_ms * 1000000ull) {
        if (g->in.req_speed || g->in.req_force)
            rt_gate_logf(g, "no command for %u ms: asking for zero", g->cmd_timeout_ms);
        g->in.req_speed = 0;
        g->in.req_force = 0;
        g->last_cmd_ns = 0;
    }
    if (g->sense_timeout_ms && g->last_sense_ns &&
        now_ns - g->last_sense_ns > (uint64_t)g->sense_timeout_ms * 1000000ull && g->in.person_mm != 0) {
        rt_gate_logf(g, "person sensor silent for %u ms: treating it as someone right next to the machine", g->sense_timeout_ms);
        g->in.person_mm = 0;
    }

    rt_gate_eval(g, now_ns, &d);

    dt = g->last_tick_ns && now_ns > g->last_tick_ns ? (double)(now_ns - g->last_tick_ns) / 1e9 : 0.0;
    if (dt > 0.1) dt = 0.1;
    g->last_tick_ns = now_ns;

    target = (double)(d.req_speed < d.cap[RT_CAP_SPEED] ? d.req_speed : d.cap[RT_CAP_SPEED]);
    if (d.faulted) target = 0;
    accel = (double)d.cap[RT_CAP_ACCEL];
    if (target > g->out_speed) {
        double step = accel * dt;
        g->out_speed = (target - g->out_speed < step) ? target : g->out_speed + step;
    } else if (target < g->out_speed) {
        double step = (double)g->decel_max * dt;
        g->out_speed = (g->out_speed - target < step) ? target : g->out_speed - step;
    }
    g->out_force = d.req_force < d.cap[RT_CAP_FORCE] ? d.req_force : d.cap[RT_CAP_FORCE];
    if (d.faulted) g->out_force = 0;

    /* near miss: a person inside near_miss_mm while moving faster than
     * near_miss_speed. Logged once per episode. */
    if (g->in.person_mm < g->near_miss_mm && g->out_speed > g->near_miss_speed) {
        if (now_ns > g->near_miss_until_ns) {
            rt_event_t *e = &g->events[g->event_seq % RT_MAX_EVENTS];
            e->unix_time = rt_unix_time();
            e->person_mm = g->in.person_mm;
            e->speed = (uint32_t)g->out_speed;
            e->binding_rule = d.binding[RT_CAP_SPEED];
            e->seq = ++g->event_seq;
            rt_gate_logf(g, "NEAR MISS #%u: person at %u mm while moving at %u mm/s", e->seq, e->person_mm, e->speed);
            for (k = 15; k > 0; k--) g->near_miss_times_ns[k] = g->near_miss_times_ns[k - 1];
            g->near_miss_times_ns[0] = now_ns;
        }
        g->near_miss_until_ns = now_ns + 3000000000ull;
    }
    {
        uint32_t cnt = 0;
        for (k = 0; k < 16; k++)
            if (g->near_miss_times_ns[k] && now_ns - g->near_miss_times_ns[k] < 3600ull * 1000000000ull) cnt++;
        g->in.near_miss_count = cnt;
    }

    if (speed_out) *speed_out = (uint32_t)(g->out_speed + 0.5);
    if (force_out) *force_out = g->out_force;
}

/* ---------------- signed removal ---------------- */

int rt_removal_message(char *out, size_t cap, const char *machine_id, uint32_t id,
                       const uint8_t hash[32], const uint8_t nonce[16])
{
    char h[65], n[33];
    int k;
    rt_hex(h, hash, 32);
    rt_hex(n, nonce, 16);
    k = snprintf(out, cap, "RATCHET-REMOVE v1 machine=%s rule=%u hash=%s nonce=%s", machine_id, id, h, n);
    return (k > 0 && (size_t)k < cap) ? k : -1;
}

int rt_gate_remove_request(rt_gate_t *g, uint32_t id, uint64_t now_ns, char *msg_out, size_t cap, char *nonce_hex_out)
{
    rt_rule_t *r = rt_gate_find(g, id);
    int k, slot = 0;
    uint64_t oldest = UINT64_MAX;
    if (!r) return -1;
    for (k = 0; k < 4; k++) {
        if (!g->pend[k].used || g->pend[k].expires_ns < now_ns) { slot = k; break; }
        if (g->pend[k].expires_ns < oldest) { oldest = g->pend[k].expires_ns; slot = k; }
    }
    g->pend[slot].used = 1;
    g->pend[slot].rule_id = id;
    g->pend[slot].expires_ns = now_ns + 300ull * 1000000000ull; /* 5 minutes */
    if (rt_random(g->pend[slot].nonce, 16) != 0) return -1;
    rt_hex(nonce_hex_out, g->pend[slot].nonce, 16);
    rt_gate_logf(g, "removal of rule %u requested: waiting for a supervisor's signature", id);
    return rt_removal_message(msg_out, cap, g->machine_id, id, r->hash, g->pend[slot].nonce) < 0 ? -1 : 0;
}

int rt_gate_remove(rt_gate_t *g, uint32_t id, const char *nonce_hex, const char *sig_hex,
                   uint64_t now_ns, char *err, size_t errcap)
{
    rt_rule_t *r = rt_gate_find(g, id);
    uint8_t nonce[16], sig[64];
    char msg[256];
    int k, slot = -1, mlen;
    if (!r) { snprintf(err, errcap, "no rule %u", id); return -1; }
    if (!g->have_pk) { snprintf(err, errcap, "no supervisor key is installed, so no rule can be removed"); return -1; }
    if (rt_unhex(nonce, 16, nonce_hex) || rt_unhex(sig, 64, sig_hex)) { snprintf(err, errcap, "bad nonce or signature format"); return -1; }
    for (k = 0; k < 4; k++)
        if (g->pend[k].used && g->pend[k].rule_id == id && !memcmp(g->pend[k].nonce, nonce, 16)) { slot = k; break; }
    if (slot < 0) { snprintf(err, errcap, "unknown or already used approval code; ask for a new one"); return -1; }
    if (g->pend[slot].expires_ns < now_ns) { g->pend[slot].used = 0; snprintf(err, errcap, "approval code expired; ask for a new one"); return -1; }
    mlen = rt_removal_message(msg, sizeof msg, g->machine_id, id, r->hash, nonce);
    if (mlen < 0 || crypto_eddsa_check(sig, g->supervisor_pk, (const uint8_t *)msg, (size_t)mlen) != 0) {
        rt_gate_logf(g, "DENIED removal of rule %u: signature does not match the supervisor key", id);
        snprintf(err, errcap, "signature does not match the supervisor key");
        return -1;
    }
    g->pend[slot].used = 0; /* one use only */
    {
        char path[320];
        if (g->state_dir[0] && rule_path(g, id, path, sizeof path) == 0) unlink(path);
    }
    rt_gate_logf(g, "removed rule %u \"%s\" with a supervisor's signed approval", id, r->name);
    free(r->code);
    memset(r, 0, sizeof *r);
    return 0;
}
