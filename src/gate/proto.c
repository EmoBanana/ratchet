/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * proto.c - request/response text protocol. Every input is untrusted.
 *
 *   PING
 *   CMD <speed_mm_s> [force_n]                 operator / program command
 *   SENSE key=value [key=value ...]            sensor readings
 *   CHECK <code_hex>                           dry-run the verifier
 *   LOAD <origin> <author> <name_hex> <code_hex> [src_hex]
 *   LIST | SHOW <id> | STATUS | JSON | STATS
 *   EVENTS [since_seq] | LOG [since_seq]
 *   REMOVE-REQ <id>                            -> message to sign + nonce
 *   REMOVE <id> <nonce_hex> <sig_hex>          needs the supervisor's signature
 *
 * There is deliberately no command that raises a limit, edits a rule or
 * changes a timeout. Loosening exists only as REMOVE with a signature.
 */
#include "ratchet/proto.h"
#include "ratchet/vm.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *p; size_t cap, len; } sb_t;

static void sbf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sbf(sb_t *b, const char *fmt, ...)
{
    va_list ap;
    int k;
    if (b->len + 1 >= b->cap) return;
    va_start(ap, fmt);
    k = vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    b->len += (size_t)k;
    if (b->len >= b->cap) b->len = b->cap - 1;
}

/* JSON string, escaped */
static void sbj(sb_t *b, const char *s)
{
    sbf(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') sbf(b, "\\%c", c);
        else if (c == '\n') sbf(b, "\\n");
        else if (c < 0x20 || c >= 0x7f) sbf(b, "\\u%04x", c);
        else sbf(b, "%c", c);
    }
    sbf(b, "\"");
}

static const char *cap_names[RT_NUM_CAPS] = {"speed", "force", "accel", "reserved"};

static int parse_u32(const char *s, uint32_t *v)
{
    char *end;
    unsigned long x;
    if (!s || !*s || *s == '-') return -1;
    x = strtoul(s, &end, 0);
    if (*end || x > 0xFFFFFFFFul) return -1;
    *v = (uint32_t)x;
    return 0;
}

/* split into at most max tokens on spaces (in place) */
static int split(char *s, char **tok, int max)
{
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        tok[n++] = s;
        while (*s && *s != ' ' && *s != '\t') s++;
        if (*s) *s++ = 0;
    }
    return n;
}

static int hex_to_code(const char *hex, rt_insn_t **code, size_t *n)
{
    size_t len = strlen(hex), bytes;
    if (len == 0 || len % 16) return -1;
    bytes = len / 2;
    if (bytes / sizeof(rt_insn_t) > RT_MAX_INSNS) return -1;
    *code = malloc(bytes);
    if (!*code) return -1;
    if (rt_unhex((uint8_t *)*code, bytes, hex)) { free(*code); *code = NULL; return -1; }
    *n = bytes / sizeof(rt_insn_t);
    return 0;
}

static int hex_to_str(const char *hex, char *out, size_t cap)
{
    size_t len = strlen(hex), k;
    if (len % 2 || len / 2 >= cap) return -1;
    if (rt_unhex((uint8_t *)out, len / 2, hex)) return -1;
    out[len / 2] = 0;
    for (k = 0; k < len / 2; k++) if (out[k] == 0) return -1;
    return 0;
}

/* the report's message starts with the code name; don't say it twice */
const char *rt_verify_msg_body(const rt_verify_report_t *rep)
{
    const char *nm = rt_verr_name(rep->code), *m = rep->msg;
    size_t k = strlen(nm);
    if (!strncmp(m, nm, k)) {
        m += k;
        if (!strncmp(m, ": ", 2)) m += 2;
        else if (*m == ' ') m++;
    }
    return m;
}

static void reject(sb_t *b, const rt_verify_report_t *rep)
{
    sbf(b, "REJECT %s pc=%d %s\n", rt_verr_name(rep->code), rep->pc, rt_verify_msg_body(rep));
}

static void report_lines(sb_t *b, const rt_verify_report_t *rep)
{
    int c;
    sbf(b, "insns=%u wcet_insns=%u\n", (unsigned)rep->n_insns, rep->wcet_insns);
    for (c = 0; c < 3; c++)
        if (rep->caps_mask & (1u << c))
            sbf(b, "lowers %s to between %u and %u\n", cap_names[c], rep->cap_lower[c], rep->cap_upper[c]);
}

static void rule_line(sb_t *b, const rt_rule_t *r)
{
    sbf(b, "RULE id=%u origin=%s author=%s wcet=%u lost_mm=%.0f binding_ms=%llu faults=%llu name=%s\n",
        r->id, rt_origin_name(r->origin), r->author, r->wcet_insns, r->lost_mm,
        (unsigned long long)r->binding_ms[0], (unsigned long long)r->faults, r->name);
}

static const char *bind_name(rt_gate_t *g, int32_t id)
{
    rt_rule_t *r;
    if (id < 0) return "factory maximum";
    r = rt_gate_find(g, (uint32_t)id);
    return r ? r->name : "?";
}

static void status_text(rt_gate_t *g, const rt_world_t *w, sb_t *b)
{
    const rt_decision_t *d = &g->last;
    int c;
    sbf(b, "OK\nmachine=%s platform=%s rules=%d\n", g->machine_id, w->platform, rt_gate_count(g));
    sbf(b, "requested=%u setpoint=%.0f motor=%.0f mm/s\n", d->req_speed, g->out_speed, w->motor_speed);
    for (c = 0; c < 3; c++)
        sbf(b, "cap_%s=%u by=%s\n", cap_names[c], d->cap[c], bind_name(g, d->binding[c]));
    if (g->in.person_mm == RT_NONE) sbf(b, "person_mm=none");
    else sbf(b, "person_mm=%u", g->in.person_mm);
    sbf(b, " near_misses_last_hour=%u flags=%u zone=%u\n", g->in.near_miss_count, g->in.flags, g->in.zone);
    sbf(b, "check_ns last=%u min=%u avg=%llu p99=%u max=%u n=%llu\n", d->eval_ns,
        g->evals ? g->eval_ns_min : 0, (unsigned long long)(g->evals ? g->eval_ns_sum / g->evals : 0),
        rt_gate_p99_ns(g), g->eval_ns_max, (unsigned long long)g->evals);
}

static void status_json(rt_gate_t *g, const rt_world_t *w, sb_t *b)
{
    const rt_decision_t *d = &g->last;
    int c, k, first;
    uint32_t s;
    sbf(b, "{\"machine\":");
    sbj(b, g->machine_id);
    sbf(b, ",\"platform\":");
    sbj(b, w->platform);
    sbf(b, ",\"tick_hz\":%u,\"unix\":%lld", w->tick_hz, (long long)rt_unix_time());
    sbf(b, ",\"requested\":%u,\"setpoint\":%.1f,\"motor_speed\":%.1f,\"motor_pos_mm\":%.0f,\"motor_watchdog_trips\":%llu",
        d->req_speed, g->out_speed, w->motor_speed, w->motor_pos_mm, (unsigned long long)w->motor_trips);
    sbf(b, ",\"factory\":{\"speed\":%u,\"force\":%u,\"accel\":%u}", g->lim.cap_max[0], g->lim.cap_max[1], g->lim.cap_max[2]);
    sbf(b, ",\"caps\":{");
    for (c = 0; c < 3; c++) {
        sbf(b, "%s\"%s\":{\"value\":%u,\"rule\":%d,\"by\":", c ? "," : "", cap_names[c], d->cap[c], d->binding[c]);
        sbj(b, bind_name(g, d->binding[c]));
        sbf(b, ",\"reason\":%llu}", (unsigned long long)d->reason[c]);
    }
    sbf(b, "},\"faulted\":%d", d->faulted);
    sbf(b, ",\"inputs\":{\"person_mm\":%u,\"zone\":%u,\"load_kg\":%u,\"operator_level\":%u,\"minute_of_day\":%u,\"flags\":%u,\"near_miss_count\":%u}",
        g->in.person_mm, g->in.zone, g->in.load_kg, g->in.operator_level, g->in.minute_of_day, g->in.flags, g->in.near_miss_count);
    sbf(b, ",\"check_ns\":{\"last\":%u,\"min\":%u,\"avg\":%llu,\"p99\":%u,\"max\":%u,\"n\":%llu}",
        d->eval_ns, g->evals ? g->eval_ns_min : 0, (unsigned long long)(g->evals ? g->eval_ns_sum / g->evals : 0),
        rt_gate_p99_ns(g), g->eval_ns_max, (unsigned long long)g->evals);
    sbf(b, ",\"rules\":[");
    first = 1;
    for (k = 0; k < RT_MAX_RULES; k++) {
        const rt_rule_t *r = &g->rules[k];
        char h[65];
        if (!r->used) continue;
        rt_hex(h, r->hash, 32);
        sbf(b, "%s{\"id\":%u,\"origin\":\"%s\",\"author\":", first ? "" : ",", r->id, rt_origin_name(r->origin));
        sbj(b, r->author);
        sbf(b, ",\"name\":");
        sbj(b, r->name);
        sbf(b, ",\"insns\":%u,\"wcet\":%u,\"caps_mask\":%u,\"lost_mm\":%.0f,\"binding_ms\":[%llu,%llu,%llu],\"faults\":%llu,\"loaded\":%lld,\"hash\":\"%s\"}",
            (unsigned)r->n, r->wcet_insns, r->caps_mask, r->lost_mm,
            (unsigned long long)r->binding_ms[0], (unsigned long long)r->binding_ms[1], (unsigned long long)r->binding_ms[2],
            (unsigned long long)r->faults, (long long)r->loaded_unix, h);
        first = 0;
    }
    sbf(b, "],\"event_seq\":%u,\"events\":[", g->event_seq);
    first = 1;
    for (s = g->event_seq > RT_MAX_EVENTS ? g->event_seq - RT_MAX_EVENTS + 1 : 1; s && s <= g->event_seq; s++) {
        const rt_event_t *e = &g->events[(s - 1) % RT_MAX_EVENTS];
        sbf(b, "%s{\"seq\":%u,\"unix\":%lld,\"person_mm\":%u,\"speed\":%u,\"rule\":%d}", first ? "" : ",",
            e->seq, (long long)e->unix_time, e->person_mm, e->speed, e->binding_rule);
        first = 0;
    }
    sbf(b, "],\"log_seq\":%u,\"log\":[", g->log_seq);
    first = 1;
    for (s = g->log_seq > 12 ? g->log_seq - 12 : 0; s < g->log_seq; s++) {
        if (!first) sbf(b, ",");
        sbf(b, "{\"seq\":%u,\"text\":", s + 1);
        sbj(b, g->log[s % RT_MAX_LOG]);
        sbf(b, "}");
        first = 0;
    }
    sbf(b, "]}\n");
}

size_t rt_proto_handle(rt_gate_t *g, const rt_world_t *w, const rt_peer_t *peer,
                       const char *req, char *out, size_t cap, uint64_t now_ns)
{
    sb_t b = {out, cap, 0};
    char *line, *tok[8];
    int nt;
    size_t len;

    out[0] = 0;
    len = strlen(req);
    if (len > RT_PROTO_MAX_REQ) { sbf(&b, "ERR request too long\n"); return b.len; }
    line = malloc(len + 1);
    if (!line) { sbf(&b, "ERR out of memory\n"); return b.len; }
    memcpy(line, req, len + 1);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
    nt = split(line, tok, 8);
    if (nt == 0) { sbf(&b, "ERR empty request\n"); goto done; }

    if (!strcmp(tok[0], "PING")) {
        sbf(&b, "OK pong %s\n", g->machine_id);
    } else if (!strcmp(tok[0], "CMD")) {
        uint32_t sp, f = 0;
        if (nt < 2 || parse_u32(tok[1], &sp) || (nt > 2 && parse_u32(tok[2], &f))) { sbf(&b, "ERR usage: CMD <speed> [force]\n"); goto done; }
        rt_gate_command(g, sp, f, now_ns);
        sbf(&b, "OK setpoint=%.0f cap_speed=%u by=%s\n", g->out_speed, g->last.cap[0], bind_name(g, g->last.binding[0]));
    } else if (!strcmp(tok[0], "SENSE")) {
        /* re-split: SENSE can carry many pairs */
        char *p = (char *)req + (tok[0] - line) + 5, buf[512], *pairs[16];
        int np, k;
        snprintf(buf, sizeof buf, "%s", p);
        np = split(buf, pairs, 16);
        for (k = 0; k < np; k++) {
            char *eq = strchr(pairs[k], '=');
            uint32_t v;
            if (!eq) { sbf(&b, "ERR expected key=value, got %.40s\n", pairs[k]); goto done; }
            *eq = 0;
            if (!strcmp(eq + 1, "none")) v = RT_NONE;
            else if (parse_u32(eq + 1, &v)) { sbf(&b, "ERR bad number for %.40s\n", pairs[k]); goto done; }
            if (rt_gate_sense(g, pairs[k], v, now_ns)) { sbf(&b, "ERR %.40s is not a sensor input\n", pairs[k]); goto done; }
        }
        sbf(&b, "OK\n");
    } else if (!strcmp(tok[0], "CHECK")) {
        rt_insn_t *code;
        size_t n;
        rt_verify_report_t rep;
        if (nt < 2 || hex_to_code(tok[1], &code, &n)) { sbf(&b, "ERR usage: CHECK <code_hex> (whole 8-byte instructions, at most %d)\n", RT_MAX_INSNS); goto done; }
        if (rt_verify(code, n, &g->lim, &rep) == 0) { sbf(&b, "OK would load\n"); report_lines(&b, &rep); }
        else reject(&b, &rep);
        free(code);
    } else if (!strcmp(tok[0], "LOAD")) {
        rt_insn_t *code;
        size_t n;
        rt_verify_report_t rep;
        rt_origin_t origin;
        char name[64], *src = NULL;
        uint32_t id;
        if (nt < 5) { sbf(&b, "ERR usage: LOAD <origin> <author> <name_hex> <code_hex> [src_hex]\n"); goto done; }
        if (rt_origin_parse(tok[1], &origin)) { sbf(&b, "ERR origin must be factory, site, ai or operator\n"); goto done; }
        if (peer && peer->origin_locked) origin = peer->origin;
        if (hex_to_str(tok[3], name, sizeof name)) { sbf(&b, "ERR bad name\n"); goto done; }
        if (hex_to_code(tok[4], &code, &n)) { sbf(&b, "ERR bad code (whole 8-byte instructions, at most %d)\n", RT_MAX_INSNS); goto done; }
        if (nt > 5) {
            src = malloc(RT_SRC_MAX);
            if (src && hex_to_str(tok[5], src, RT_SRC_MAX)) { free(src); src = NULL; }
        }
        if (rt_gate_add(g, origin, tok[2], name, src, code, n, &id, &rep) == 0) {
            sbf(&b, "OK id=%u\n", id);
            report_lines(&b, &rep);
        } else {
            reject(&b, &rep);
        }
        free(src);
        free(code);
    } else if (!strcmp(tok[0], "LIST")) {
        int k;
        sbf(&b, "OK %d rules\n", rt_gate_count(g));
        for (k = 0; k < RT_MAX_RULES; k++) if (g->rules[k].used) rule_line(&b, &g->rules[k]);
    } else if (!strcmp(tok[0], "SHOW")) {
        uint32_t id;
        rt_rule_t *r;
        size_t pc;
        char h[65], dis[96];
        if (nt < 2 || parse_u32(tok[1], &id) || !(r = rt_gate_find(g, id))) { sbf(&b, "ERR no such rule\n"); goto done; }
        rt_hex(h, r->hash, 32);
        sbf(&b, "OK\n");
        rule_line(&b, r);
        sbf(&b, "hash=%s\n--- source\n%s\n--- bytecode\n", h, r->src[0] ? r->src : "(loaded as bytecode)");
        for (pc = 0; pc < r->n; pc++) {
            rt_disasm_one(r->code, r->n, pc, dis, sizeof dis);
            sbf(&b, "%4u: %s\n", (unsigned)pc, dis);
            if (r->code[pc].op == RT_LDDW) pc++;
        }
    } else if (!strcmp(tok[0], "STATUS")) {
        status_text(g, w, &b);
    } else if (!strcmp(tok[0], "DASH")) {
        /* one compact line for the live console */
        const rt_decision_t *d = &g->last;
        sbf(&b, "OK sp=%.0f motor=%.0f pos=%.0f req=%u cap=%u by_id=%d rules=%d person=%u flags=%u nm=%u "
                "last_ns=%u p99_ns=%u max_ns=%u n=%llu ev=%u log=%u faulted=%d trips=%llu op=%u\nby=%s\n",
            g->out_speed, w->motor_speed, w->motor_pos_mm, d->req_speed, d->cap[0], d->binding[0], rt_gate_count(g),
            g->in.person_mm, g->in.flags, g->in.near_miss_count, d->eval_ns, rt_gate_p99_ns(g), g->eval_ns_max,
            (unsigned long long)g->evals, g->event_seq, g->log_seq, d->faulted, (unsigned long long)w->motor_trips,
            g->in.operator_level, bind_name(g, d->binding[0]));
    } else if (!strcmp(tok[0], "JSON")) {
        status_json(g, w, &b);
    } else if (!strcmp(tok[0], "STATS")) {
        int k;
        sbf(&b, "OK checks=%llu p99_ns=%u max_ns=%u\n", (unsigned long long)g->evals, rt_gate_p99_ns(g), g->eval_ns_max);
        for (k = 0; k < RT_HIST_BUCKETS; k++)
            if (g->hist[k]) sbf(&b, "%s%u ns: %u\n", k == RT_HIST_BUCKETS - 1 ? ">=" : "<", (k + 1) * 250 - (k == RT_HIST_BUCKETS - 1 ? 250 : 0), g->hist[k]);
    } else if (!strcmp(tok[0], "EVENTS")) {
        uint32_t since = 0, s;
        if (nt > 1) parse_u32(tok[1], &since);
        sbf(&b, "OK seq=%u\n", g->event_seq);
        s = since + 1;
        if (g->event_seq >= RT_MAX_EVENTS && s + RT_MAX_EVENTS <= g->event_seq) s = g->event_seq - RT_MAX_EVENTS + 1;
        for (; s <= g->event_seq; s++) {
            const rt_event_t *e = &g->events[(s - 1) % RT_MAX_EVENTS];
            sbf(&b, "EVENT seq=%u unix=%lld person_mm=%u speed=%u rule=%d\n", e->seq, (long long)e->unix_time,
                e->person_mm, e->speed, e->binding_rule);
        }
    } else if (!strcmp(tok[0], "LOG")) {
        uint32_t since = 0, s;
        if (nt > 1) parse_u32(tok[1], &since);
        sbf(&b, "OK seq=%u\n", g->log_seq);
        s = since;
        if (g->log_seq > RT_MAX_LOG && s < g->log_seq - RT_MAX_LOG) s = g->log_seq - RT_MAX_LOG;
        for (; s < g->log_seq; s++) sbf(&b, "%u %s\n", s + 1, g->log[s % RT_MAX_LOG]);
    } else if (!strcmp(tok[0], "REMOVE-REQ")) {
        uint32_t id;
        char msg[256], nonce[33];
        if (nt < 2 || parse_u32(tok[1], &id) || rt_gate_remove_request(g, id, now_ns, msg, sizeof msg, nonce)) { sbf(&b, "ERR no such rule\n"); goto done; }
        sbf(&b, "OK nonce=%s\nsign=%s\n", nonce, msg);
    } else if (!strcmp(tok[0], "REMOVE")) {
        uint32_t id;
        char err[160];
        if (nt < 4 || parse_u32(tok[1], &id)) { sbf(&b, "ERR usage: REMOVE <id> <nonce_hex> <sig_hex>\n"); goto done; }
        if (rt_gate_remove(g, id, tok[2], tok[3], now_ns, err, sizeof err) == 0) sbf(&b, "OK removed %u\n", id);
        else sbf(&b, "ERR %s\n", err);
    } else {
        sbf(&b, "ERR unknown command; try PING, CMD, SENSE, CHECK, LOAD, LIST, SHOW, STATUS, DASH, JSON, STATS, EVENTS, LOG, REMOVE-REQ, REMOVE\n");
    }
done:
    free(line);
    return b.len;
}
