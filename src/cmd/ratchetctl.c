/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchetctl - the tool for people (and the AI writer) to talk to the gate.
 *
 * Offline (no gate needed):
 *   ratchetctl check FILE            compile/assemble + verify, show bytecode
 *   ratchetctl keygen DIR            make a supervisor key pair
 *   ratchetctl sign KEYFILE MESSAGE  sign a removal message (on the supervisor's device)
 * Talking to the gate:
 *   ratchetctl load FILE|- [--origin ai|site|operator|factory] [--author A] [--name N]
 *   ratchetctl list | show ID | status | json | stats | events [SINCE] | log [SINCE]
 *   ratchetctl review ID             keep / adjust / remove card for one rule
 *   ratchetctl cmd SPEED [FORCE]     ratchetctl sense key=value ...
 *   ratchetctl remove ID --key KEYFILE   one-step signed removal (asks you to type yes)
 *   ratchetctl remove-request ID     two-step: print the message to sign elsewhere
 *   ratchetctl remove ID NONCE SIG   two-step: hand in the signature
 *   ratchetctl raw 'REQUEST LINE'
 * FILE: .rdl rule language, .rasm assembler, .o clang BPF object, .bin raw bytecode.
 * Global: --gate PATH (default /tmp/ratchet.sock on Linux, /dev/ratchet on QNX)
 */
#include "ratchet/gate.h"
#include "ratchet/rdl.h"
#include "ratchet/isa.h"
#include "ratchet/verify.h"
#include "ratchet/proto.h"
#include "client.h"
#include "monocypher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef RATCHET_NO_WINSZ
#include <sys/ioctl.h>
#endif

#define RESP_MAX 65536

static const char *gate_path = RT_DEFAULT_GATE;
static char resp[RESP_MAX];

static int request(const char *req)
{
    if (rt_client_request(gate_path, req, resp, sizeof resp) != 0) {
        fputs(resp[0] ? resp : "ERR no answer from the gate\n", stderr);
        return -1;
    }
    return 0;
}

static int ends_with(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

static char *read_file(const char *path, size_t *len)
{
    FILE *f = strcmp(path, "-") ? fopen(path, "rb") : stdin;
    char *buf = NULL;
    size_t n = 0, cap = 0;
    if (!f) { perror(path); return NULL; }
    for (;;) {
        size_t r;
        if (n + 4096 + 1 > cap) {
            char *nb;
            cap = cap ? cap * 2 : 8192;
            if (cap > (1u << 20)) { fprintf(stderr, "%s: too large\n", path); free(buf); return NULL; }
            nb = realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        r = fread(buf + n, 1, 4096, f);
        n += r;
        if (r < 4096) break;
    }
    if (f != stdin) fclose(f);
    buf[n] = 0;
    *len = n;
    return buf;
}

/* Turn FILE into bytecode. *src_out is the rule text when there is one. */
static int build(const char *path, int force_rdl, rt_insn_t **code, size_t *n, char *name, size_t namecap, char **src_out)
{
    size_t len;
    char *buf = read_file(path, &len);
    *src_out = NULL;
    if (!buf) return -1;
    if (force_rdl || ends_with(path, ".rdl") || !strcmp(path, "-")) {
        rdl_result_t r;
        if (rdl_compile(buf, &r) != 0) {
            fprintf(stdout, "COMPILE_ERROR line=%d %s\n", r.err_line, r.err);
            free(buf);
            return 1;
        }
        *code = r.code;
        *n = r.n;
        if (r.name[0] && !name[0]) snprintf(name, namecap, "%s", r.name);
        *src_out = buf;
        return 0;
    }
    if (ends_with(path, ".rasm") || ends_with(path, ".s")) {
        rt_asm_result_t a;
        if (rt_assemble(buf, &a) != 0) {
            fprintf(stdout, "ASSEMBLE_ERROR line=%d %s\n", a.err_line, a.err);
            free(buf);
            return 1;
        }
        *code = a.code;
        *n = a.n;
        *src_out = buf;
        return 0;
    }
    if (ends_with(path, ".o")) {
        char err[160];
        if (rt_load_elf_text((const uint8_t *)buf, len, code, n, err, sizeof err) != 0) {
            fprintf(stdout, "ELF_ERROR %s\n", err);
            free(buf);
            return 1;
        }
        free(buf);
        return 0;
    }
    if (len % sizeof(rt_insn_t) || len == 0) { fprintf(stdout, "ERR %s is not whole 8-byte instructions\n", path); free(buf); return 1; }
    *code = malloc(len);
    if (!*code) { free(buf); return -1; }
    memcpy(*code, buf, len);
    *n = len / sizeof(rt_insn_t);
    free(buf);
    return 0;
}

/* ---- terminal look ------------------------------------------------------
 * On a terminal, draw like ratchet-console: its colours and rounded boxes.
 * Piped or redirected output stays exactly the plain lines, so scripts, the
 * AI writer and the tests read the same text. RATCHET_PLAIN=1 forces plain. */
static int FANCY;
static struct {
    const char *rst, *bold, *dim, *frame, *green, *red, *yellow, *cyan, *white;
    const char *tl, *tr, *bl, *br, *h, *v, *dot;
} L;

static void setup_look(void)
{
    const char *term = getenv("TERM");
    int dumb = term && !strcmp(term, "dumb");
    int c256 = term && strstr(term, "256");
    FANCY = isatty(1) && !dumb && !getenv("RATCHET_PLAIN");
    L.rst = L.bold = L.dim = L.frame = L.green = L.red = L.yellow = L.cyan = L.white = "";
    if (FANCY && !getenv("NO_COLOR")) {
        L.rst = "\033[0m";
        L.bold = "\033[1m";
        L.dim = c256 ? "\033[38;5;245m" : "\033[2m";
        L.frame = c256 ? "\033[38;5;240m" : "\033[2m";
        L.green = c256 ? "\033[38;5;78m" : "\033[32m";
        L.red = c256 ? "\033[38;5;203m" : "\033[31m";
        L.yellow = c256 ? "\033[38;5;221m" : "\033[33m";
        L.cyan = c256 ? "\033[38;5;80m" : "\033[36m";
        L.white = c256 ? "\033[38;5;252m" : "\033[37m";
    }
    if (getenv("RATCHET_ASCII")) {
        L.tl = L.tr = L.bl = L.br = "+"; L.h = "-"; L.v = "|"; L.dot = "*";
    } else {
        L.tl = "\xE2\x95\xAD"; L.tr = "\xE2\x95\xAE"; L.bl = "\xE2\x95\xB0"; L.br = "\xE2\x95\xAF";
        L.h = "\xE2\x94\x80"; L.v = "\xE2\x94\x82"; L.dot = "\xE2\x97\x8F";
    }
}

static int cols(void)
{
    int c = 80;
#if !defined(RATCHET_NO_WINSZ) && defined(TIOCGWINSZ)
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) c = ws.ws_col;
#endif
    return c < 60 ? 60 : c > 100 ? 100 : c;
}

static void hline(int n) { while (n-- > 0) fputs(L.h, stdout); }

static void box_top(const char *title, int w)
{
    int t = (int)strlen(title);
    if (t > w - 6) t = w - 6;
    printf("%s%s%s%s %s%.*s%s %s", L.frame, L.tl, L.h, L.rst, L.cyan, t, title, L.rst, L.frame);
    hline(w - 5 - t);
    printf("%s%s\n", L.tr, L.rst);
}

/* one row: text already coloured, vis = its width on screen */
static void box_row(const char *text, int vis, int w)
{
    printf("%s%s%s %s%*s %s%s%s\n", L.frame, L.v, L.rst, text, w - 4 - vis > 0 ? w - 4 - vis : 0, "", L.frame, L.v, L.rst);
}

static void box_bottom(int w)
{
    printf("%s%s", L.frame, L.bl);
    hline(w - 2);
    printf("%s%s\n", L.br, L.rst);
}

/* print words of text in color, wrapping at the terminal edge; continuation lines start at indent */
static void wrap_words(const char *text, int col, int indent, const char *color)
{
    int w = cols();
    const char *p = text;
    fputs(color, stdout);
    while (*p) {
        const char *e = p;
        int len;
        while (*e && *e != ' ' && *e != '\n') e++;
        len = (int)(e - p);
        if (col > indent && col + 1 + len > w - 1) { printf("%s\n%*s%s", L.rst, indent, "", color); col = indent; }
        else if (col > indent) { putchar(' '); col++; }
        printf("%.*s", len, p);
        col += len;
        p = e;
        while (*p == ' ') p++;
        if (*p == '\n') { printf("%s\n%*s%s", L.rst, indent, "", color); col = indent; p++; }
    }
    printf("%s\n", L.rst);
}

/* " ● HEAD rest": HEAD bold in color, rest wrapped under it */
static void say(const char *color, const char *head, int headlen, const char *rest)
{
    printf(" %s%s %s%.*s%s", color, L.dot, L.bold, headlen, head, L.rst);
    if (rest && *rest) wrap_words(rest, 3 + headlen, 3, L.white);
    else putchar('\n');
}

/* a gate answer on a terminal: OK green, REJECT and errors red, details under it */
static void show_resp(const char *r)
{
    const char *nl, *rest;
    if (!FANCY) { fputs(r, stdout); return; }
    nl = strchr(r, '\n');
    if (!strncmp(r, "REJECT ", 7)) {
        const char *sp = strchr(r + 7, ' ');
        const char *sp2 = sp ? strchr(sp + 1, ' ') : NULL;
        int hl = sp2 && (!nl || sp2 < nl) ? (int)(sp2 - r) : nl ? (int)(nl - r) : (int)strlen(r);
        char body[1024];
        int bl = nl ? (int)(nl - r) - hl : (int)strlen(r) - hl;
        snprintf(body, sizeof body, "%.*s", bl > 0 ? bl - 1 : 0, r + hl + 1);
        say(L.red, r, hl, body);
    } else {
        say(strncmp(r, "OK", 2) ? L.red : L.green, r, nl ? (int)(nl - r) : (int)strlen(r), NULL);
    }
    rest = nl ? nl + 1 : "";
    while (*rest) {
        const char *e = strchr(rest, '\n');
        int len = e ? (int)(e - rest) : (int)strlen(rest);
        printf("   %s%.*s%s\n", L.white, len, rest, L.rst);
        rest = e ? e + 1 : rest + len;
    }
}

static void print_disasm(const rt_insn_t *code, size_t n)
{
    size_t pc;
    char dis[96];
    int w = cols();
    if (FANCY) box_top("eBPF bytecode", w);
    for (pc = 0; pc < n; pc++) {
        rt_disasm_one(code, n, pc, dis, sizeof dis);
        if (FANCY) {
            char row[160], *cm = strstr(dis, "  ;");
            int vis = snprintf(row, sizeof row, "%4u: %s", (unsigned)pc, dis);
            if (cm) {
                snprintf(row, sizeof row, "%s%4u:%s %s%.*s%s%s%s", L.dim, (unsigned)pc, L.rst, L.white,
                         (int)(cm - dis), dis, L.dim, cm, L.rst);
            } else {
                snprintf(row, sizeof row, "%s%4u:%s %s%s%s", L.dim, (unsigned)pc, L.rst, L.white, dis, L.rst);
            }
            box_row(row, vis, w);
        } else {
            printf("  %4u: %s\n", (unsigned)pc, dis);
        }
        if (code[pc].op == RT_LDDW) pc++;
    }
    if (FANCY) box_bottom(w);
}

static void print_report(const rt_verify_report_t *rep)
{
    static const char *cn[] = {"speed", "force", "accel"};
    int c;
    if (FANCY) {
        char rest[96];
        snprintf(rest, sizeof rest, "%u instructions, at most %u run per check", (unsigned)rep->n_insns, rep->wcet_insns);
        say(L.green, "ACCEPTED:", 9, rest);
    } else {
        printf("ACCEPTED: %u instructions, at most %u run per check\n", (unsigned)rep->n_insns, rep->wcet_insns);
    }
    for (c = 0; c < 3; c++)
        if (rep->caps_mask & (1u << c))
            printf("%s%scan lower %s to between %u and %u%s\n", FANCY ? "   " : "  ", L.white, cn[c],
                   rep->cap_lower[c], rep->cap_upper[c], L.rst);
}

static int cmd_check(int argc, char **argv)
{
    rt_insn_t *code = NULL;
    size_t n = 0;
    char name[64] = "", *src = NULL;
    rt_limits_t lim;
    rt_verify_report_t rep;
    int rc, quiet = argc > 1 && !strcmp(argv[1], "-q");
    if (argc < 1) { fprintf(stderr, "usage: ratchetctl check FILE [-q]\n"); return 2; }
    rc = build(argv[0], 0, &code, &n, name, sizeof name, &src);
    free(src);
    if (rc) return rc < 0 ? 1 : 3;
    rt_limits_default(&lim);
    if (!quiet) print_disasm(code, n);
    if (rt_verify(code, n, &lim, &rep) == 0) { print_report(&rep); free(code); return 0; }
    {
        char line[1200];
        snprintf(line, sizeof line, "REJECT %s pc=%d %s\n", rt_verr_name(rep.code), rep.pc, rt_verify_msg_body(&rep));
        show_resp(line);
    }
    free(code);
    return 3;
}

static int cmd_load(int argc, char **argv)
{
    const char *origin = "site", *author = NULL, *file = NULL;
    char name[64] = "", *src = NULL, *req, *p;
    rt_insn_t *code = NULL;
    size_t n = 0, srclen;
    int k, rc, is_rdl = 0;
    for (k = 0; k < argc; k++) {
        if (!strcmp(argv[k], "--origin") && k + 1 < argc) origin = argv[++k];
        else if (!strcmp(argv[k], "--author") && k + 1 < argc) author = argv[++k];
        else if (!strcmp(argv[k], "--name") && k + 1 < argc) snprintf(name, sizeof name, "%s", argv[++k]);
        else if (!strcmp(argv[k], "--rdl")) is_rdl = 1;
        else file = argv[k];
    }
    if (!file) { fprintf(stderr, "usage: ratchetctl load FILE|- [--origin O] [--author A] [--name N]\n"); return 2; }
    if (!author) author = getenv("USER") ? getenv("USER") : "unknown";
    for (p = (char *)author; *p; p++) if (*p == ' ' || *p == '\n') { fprintf(stderr, "author must be one word\n"); return 2; }
    rc = build(file, is_rdl, &code, &n, name, sizeof name, &src);
    if (rc) return rc < 0 ? 1 : 3;
    if (!name[0]) snprintf(name, sizeof name, "%s", file);
    srclen = src ? strlen(src) : 0;
    if (srclen >= RT_SRC_MAX) srclen = RT_SRC_MAX - 1;
    req = malloc(64 + strlen(origin) + strlen(author) + 2 * sizeof name + n * 16 + srclen * 2 + 8);
    if (!req) return 1;
    p = req + sprintf(req, "LOAD %s %s ", origin, author);
    rt_hex(p, (const uint8_t *)name, strlen(name));
    p += strlen(p);
    *p++ = ' ';
    rt_hex(p, (const uint8_t *)code, n * sizeof *code);
    p += strlen(p);
    if (srclen) { *p++ = ' '; rt_hex(p, (const uint8_t *)src, srclen); }
    free(code);
    free(src);
    rc = request(req);
    free(req);
    if (rc) return 1;
    show_resp(resp);
    return !strncmp(resp, "OK", 2) ? 0 : (!strncmp(resp, "REJECT", 6) ? 3 : 1);
}

static int load_seed_file(const char *file, uint8_t sk[64], uint8_t pk[32])
{
    char buf[200];
    uint8_t seed[32];
    size_t n;
    FILE *f = fopen(file, "r");
    if (!f) { perror(file); return -1; }
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
    if (rt_unhex(seed, 32, buf)) { fprintf(stderr, "%s: expected 64 hex digits\n", file); return -1; }
    crypto_eddsa_key_pair(sk, pk, seed); /* wipes seed */
    crypto_wipe(buf, sizeof buf);
    return 0;
}

static int cmd_keygen(int argc, char **argv)
{
    uint8_t seed[32], sk[64], pk[32];
    char hex[129], path[512];
    FILE *f;
    if (argc < 1) { fprintf(stderr, "usage: ratchetctl keygen DIR\n"); return 2; }
    mkdir(argv[0], 0700);
    if (rt_random(seed, 32)) { fprintf(stderr, "no randomness available\n"); return 1; }
    rt_hex(hex, seed, 32);
    snprintf(path, sizeof path, "%s/supervisor.key", argv[0]);
    if (access(path, F_OK) == 0) { fprintf(stderr, "%s already exists; not overwriting\n", path); return 1; }
    f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    chmod(path, 0600);
    fprintf(f, "%s\n", hex);
    fclose(f);
    crypto_eddsa_key_pair(sk, pk, seed);
    crypto_wipe(hex, sizeof hex);
    crypto_wipe(sk, sizeof sk);
    rt_hex(hex, pk, 32);
    snprintf(path, sizeof path, "%s/supervisor.pub", argv[0]);
    f = fopen(path, "w");
    if (!f) { perror(path); return 1; }
    fprintf(f, "%s\n", hex);
    fclose(f);
    printf("wrote %s/supervisor.key (keep it with the supervisor) and %s/supervisor.pub (give it to ratchetd)\n", argv[0], argv[0]);
    return 0;
}

static int sign_message(const char *keyfile, const char *msg, char sig_hex[129])
{
    uint8_t sk[64], pk[32], sig[64];
    if (load_seed_file(keyfile, sk, pk)) return -1;
    crypto_eddsa_sign(sig, sk, (const uint8_t *)msg, strlen(msg));
    crypto_wipe(sk, sizeof sk);
    rt_hex(sig_hex, sig, 64);
    return 0;
}

static int cmd_sign(int argc, char **argv)
{
    char sig[129];
    if (argc < 2) { fprintf(stderr, "usage: ratchetctl sign KEYFILE 'RATCHET-REMOVE v1 ...'\n"); return 2; }
    if (strncmp(argv[1], "RATCHET-REMOVE v1 ", 18)) { fprintf(stderr, "refusing to sign something that is not a removal message\n"); return 2; }
    fprintf(stderr, "You are approving: %s\n", argv[1]);
    if (sign_message(argv[0], argv[1], sig)) return 1;
    printf("%s\n", sig);
    return 0;
}

static int show_rule_summary(const char *id)
{
    char req[64];
    snprintf(req, sizeof req, "SHOW %s", id);
    if (request(req)) return -1;
    if (strncmp(resp, "OK", 2)) { fputs(resp, stderr); return -1; }
    {
        char *src = strstr(resp, "--- source\n"), *bc = strstr(resp, "--- bytecode\n");
        char *rl = strstr(resp, "RULE ");
        if (FANCY && src && bc) {
            int w = cols();
            char *l, *e;
            *bc = 0;
            if (rl) { e = strchr(rl, '\n'); if (e) *e = 0; printf("  "); wrap_words(rl, 2, 4, L.dim); if (e) *e = '\n'; }
            box_top("rule", w);
            for (l = src + 11; *l; l = e ? e + 1 : l + strlen(l)) {
                char row[200];
                int len;
                e = strchr(l, '\n');
                len = e ? (int)(e - l) : (int)strlen(l);
                if (len > w - 4) len = w - 4;
                snprintf(row, sizeof row, "%s%.*s%s", L.white, len, l, L.rst);
                box_row(row, len, w);
                if (!e) break;
            }
            box_bottom(w);
            return 0;
        }
        if (rl) { char *e = strchr(rl, '\n'); if (e) *e = 0; printf("  %s\n", rl); if (e) *e = '\n'; }
        if (src && bc) { *bc = 0; printf("%s", src + 11); }
    }
    return 0;
}

static int cmd_remove(int argc, char **argv)
{
    const char *key = NULL;
    char req[512], nonce[64], msg[256], sig[129], answer[16];
    char *p;
    if (argc >= 3 && strcmp(argv[1], "--key")) {
        snprintf(req, sizeof req, "REMOVE %s %s %s", argv[0], argv[1], argv[2]);
        if (request(req)) return 1;
        show_resp(resp);
        return strncmp(resp, "OK", 2) ? 1 : 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--key")) key = argv[2];
    if (!key) { fprintf(stderr, "usage: ratchetctl remove ID --key KEYFILE   or   ratchetctl remove ID NONCE SIG\n"); return 2; }
    printf("%s%sRule to remove:%s\n", L.bold, L.yellow, L.rst);
    if (show_rule_summary(argv[0])) return 1;
    snprintf(req, sizeof req, "REMOVE-REQ %s", argv[0]);
    if (request(req)) return 1;
    if (strncmp(resp, "OK", 2)) { fputs(resp, stderr); return 1; }
    p = strstr(resp, "nonce=");
    if (!p || sscanf(p, "nonce=%63s", nonce) != 1) { fprintf(stderr, "bad answer from gate\n"); return 1; }
    p = strstr(resp, "sign=");
    if (!p) { fprintf(stderr, "bad answer from gate\n"); return 1; }
    snprintf(msg, sizeof msg, "%s", p + 5);
    if ((p = strchr(msg, '\n'))) *p = 0;
    printf("\n%sRemoving a rule makes the machine less careful. Type yes to sign with %s: %s", L.yellow, key, L.rst);
    fflush(stdout);
    if (!fgets(answer, sizeof answer, stdin) || strncmp(answer, "yes", 3)) { printf("Not removed.\n"); return 1; }
    if (sign_message(key, msg, sig)) return 1;
    snprintf(req, sizeof req, "REMOVE %s %s %s", argv[0], nonce, sig);
    if (request(req)) return 1;
    show_resp(resp);
    return strncmp(resp, "OK", 2) ? 1 : 0;
}

static int cmd_review(int argc, char **argv)
{
    char req[64], *line;
    unsigned id;
    double lost = 0;
    unsigned long long bms = 0;
    char who[64] = "?", origin[16] = "?";
    if (argc < 1 || sscanf(argv[0], "%u", &id) != 1) { fprintf(stderr, "usage: ratchetctl review ID\n"); return 2; }
    snprintf(req, sizeof req, "SHOW %u", id);
    if (request(req)) return 1;
    if (strncmp(resp, "OK", 2)) { fputs(resp, stderr); return 1; }
    line = strstr(resp, "RULE ");
    if (line) {
        char *nm = strstr(line, "name=");
        char *e = strchr(line, '\n');
        sscanf(line, "RULE id=%*u origin=%15s author=%63s wcet=%*u lost_mm=%lf binding_ms=%llu", origin, who, &lost, &bms);
        if (e) *e = 0;
        printf("+-----------------------------------------------------------------\n");
        printf("| Rule %u: %s\n", id, nm ? nm + 5 : "");
        printf("| Written by %s (%s). Applied the moment it passed the checker.\n", who, origin);
        printf("| Cost so far: it was the limit for %.1f s and held back %.1f m of travel.\n", bms / 1000.0, lost / 1000.0);
        printf("+-----------------------------------------------------------------\n");
        printf("| Keep:   nothing to do.\n");
        printf("| Adjust: load a narrower rule, then remove this one with your key.\n");
        printf("| Remove: ratchetctl remove %u --key supervisor.key\n", id);
        printf("+-----------------------------------------------------------------\n");
    }
    return 0;
}

int main(int argc, char **argv)
{
    int k = 1;
    const char *cmd;
    char req[1024];
    setup_look();
    if (getenv("RATCHET_GATE")) gate_path = getenv("RATCHET_GATE");
    while (k < argc && !strncmp(argv[k], "--", 2)) {
        if (!strcmp(argv[k], "--gate") && k + 1 < argc) { gate_path = argv[k + 1]; k += 2; }
        else break;
    }
    if (k >= argc) {
        fprintf(stderr, "usage: ratchetctl [--gate PATH] check|load|list|show|review|status|json|stats|events|log|cmd|sense|remove|remove-request|keygen|sign|raw ...\n");
        return 2;
    }
    cmd = argv[k++];
    argc -= k;
    argv += k;
    if (!strcmp(cmd, "check")) return cmd_check(argc, argv);
    if (!strcmp(cmd, "load")) return cmd_load(argc, argv);
    if (!strcmp(cmd, "keygen")) return cmd_keygen(argc, argv);
    if (!strcmp(cmd, "sign")) return cmd_sign(argc, argv);
    if (!strcmp(cmd, "remove")) return cmd_remove(argc, argv);
    if (!strcmp(cmd, "review")) return cmd_review(argc, argv);

    if (!strcmp(cmd, "list")) snprintf(req, sizeof req, "LIST");
    else if (!strcmp(cmd, "status")) snprintf(req, sizeof req, "STATUS");
    else if (!strcmp(cmd, "json")) snprintf(req, sizeof req, "JSON");
    else if (!strcmp(cmd, "stats")) snprintf(req, sizeof req, "STATS");
    else if (!strcmp(cmd, "show") && argc > 0) snprintf(req, sizeof req, "SHOW %.20s", argv[0]);
    else if (!strcmp(cmd, "events")) snprintf(req, sizeof req, "EVENTS %.20s", argc > 0 ? argv[0] : "0");
    else if (!strcmp(cmd, "log")) snprintf(req, sizeof req, "LOG %.20s", argc > 0 ? argv[0] : "0");
    else if (!strcmp(cmd, "remove-request") && argc > 0) snprintf(req, sizeof req, "REMOVE-REQ %.20s", argv[0]);
    else if (!strcmp(cmd, "cmd") && argc > 0) snprintf(req, sizeof req, "CMD %.20s %.20s", argv[0], argc > 1 ? argv[1] : "0");
    else if (!strcmp(cmd, "sense") && argc > 0) {
        size_t len = (size_t)snprintf(req, sizeof req, "SENSE");
        for (k = 0; k < argc && len < sizeof req - 64; k++) len += (size_t)snprintf(req + len, sizeof req - len, " %.60s", argv[k]);
    } else if (!strcmp(cmd, "raw") && argc > 0) snprintf(req, sizeof req, "%s", argv[0]);
    else { fprintf(stderr, "ratchetctl: unknown or incomplete command %s\n", cmd); return 2; }

    if (request(req)) return 1;
    if (!strcmp(cmd, "sense") || !strcmp(cmd, "cmd")) show_resp(resp);
    else fputs(resp, stdout);
    return strncmp(resp, "OK", 2) ? 1 : 0;
}
