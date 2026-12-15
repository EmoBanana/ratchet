/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchet-console - the demo screen. It plays the operator (asks for full
 * speed all the time) and the person sensor (a person you move with keys),
 * and draws what the gate allows and what the drive does.
 *
 * Keys: w walk in   a walk away   s surprise (person pops up at 0.9 m)
 *       n nobody    r rain        t night     o operator on/off   q quit
 *
 * Plain POSIX + ANSI, so it runs in a terminal on Linux, macOS and QNX.
 * It fits itself to the terminal's width (60 to 120 columns).
 *   NO_COLOR=1        no colours
 *   RATCHET_ASCII=1   plain ASCII boxes and bars (if a terminal mangles UTF-8)
 *   --width N         force a width (also RATCHET_COLS=N)
 */
#include "client.h"
#include "ratchet/ctx.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifndef RATCHET_NO_WINSZ
#include <sys/ioctl.h>
#endif

#ifdef __QNX__
#define DEFAULT_MOTOR "/dev/motor0"
#else
#define DEFAULT_MOTOR "/tmp/ratchet-motor.sock"
#endif

#define MAX_SPEED 2000.0
#define FAR_MM 12000.0
#define DANGER_MM 1500.0
#define NLOG 6

static struct termios saved;
static int raw_on;

static void restore(void)
{
    if (raw_on) tcsetattr(0, TCSANOW, &saved);
    printf("\033[0m\033[?25h\n");
    fflush(stdout);
}

static void on_signal(int s) { (void)s; restore(); _exit(0); }

static void raw_mode(void)
{
    struct termios t;
    /* never block on the keyboard: a terminal does that with VMIN = VTIME = 0
     * below, keys from a pipe need O_NONBLOCK. Not on a terminal, whose open
     * file is shared with stdout: a slow terminal would then cut frames off
     * half-written. */
    if (!isatty(0)) fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
    if (tcgetattr(0, &saved) != 0) return;
    t = saved;
    t.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(0, TCSANOW, &t);
    raw_on = 1;
    atexit(restore);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* the drive answers even when the gate is dead */
static int motor_get(const char *path, double *speed, unsigned long long *trips)
{
    char buf[128];
    ssize_t n;
    int fd;
    if (!strncmp(path, "/dev/", 5)) {
        fd = open(path, O_RDONLY);
        if (fd < 0) return -1;
        n = read(fd, buf, sizeof buf - 1);
        close(fd);
    } else {
        struct sockaddr_un sa;
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 || write(fd, "GET\n", 4) != 4) { close(fd); return -1; }
        n = read(fd, buf, sizeof buf - 1);
        close(fd);
    }
    if (n <= 0) return -1;
    buf[n] = 0;
    return sscanf(buf, "OK %lf %*f %llu", speed, trips) == 2 ? 0 : -1;
}

static void on_alarm(int sig)
{
    (void)sig;
    rt_client_timed_out = 1;
}

/* One request to the gate, given up after 300 ms: a gate that hangs must not
 * freeze the operator's screen, which reads the drive directly and shows
 * GATE NOT RESPONDING instead. */
static int ask_gate(const char *gate, const char *req, char *out, size_t cap)
{
    struct itimerval on = {{0, 0}, {0, 300000}}, off = {{0, 0}, {0, 0}};
    int r;
    rt_client_timed_out = 0;
    setitimer(ITIMER_REAL, &on, NULL);
    r = rt_client_request(gate, req, out, cap);
    setitimer(ITIMER_REAL, &off, NULL);
    return rt_client_timed_out ? -1 : r;
}

static unsigned long long field(const char *s, const char *key)
{
    const char *p = strstr(s, key);
    return p ? strtoull(p + strlen(key), NULL, 10) : 0;
}

/* ---------- look: colours and glyphs ---------- */

static struct {
    const char *rst, *bold, *dim, *accent, *frame, *green, *yellow, *red, *cyan, *magenta, *white, *alarm;
} C;
static struct {
    const char *tl, *tr, *bl, *br, *h, *v, *sub, *full, *empty, *dot, *off, *sep, *ell, *mu;
    const char *spin[8];
} G;

static void setup_look(void)
{
    const char *term = getenv("TERM");
    int color = !getenv("NO_COLOR") && !(term && !strcmp(term, "dumb"));
    int c256 = term && strstr(term, "256");
    int ascii = getenv("RATCHET_ASCII") || (term && !strcmp(term, "dumb"));
    int k;

    C.rst = C.bold = C.dim = C.accent = C.frame = C.green = C.yellow = C.red = C.cyan = C.magenta = C.white = C.alarm = "";
    if (color) {
        C.rst = "\033[0m";
        C.bold = "\033[1m";
        C.dim = c256 ? "\033[38;5;245m" : "\033[2m";
        C.accent = c256 ? "\033[38;5;209m" : "\033[33m";  /* warm orange */
        C.frame = c256 ? "\033[38;5;240m" : "\033[2m";
        C.green = c256 ? "\033[38;5;78m" : "\033[32m";
        C.yellow = c256 ? "\033[38;5;221m" : "\033[33m";
        C.red = c256 ? "\033[38;5;203m" : "\033[31m";
        C.cyan = c256 ? "\033[38;5;80m" : "\033[36m";
        C.magenta = c256 ? "\033[38;5;177m" : "\033[35m";
        C.white = c256 ? "\033[38;5;252m" : "\033[37m";
        C.alarm = "\033[1;97;41m";
    }
    if (ascii) {
        G.tl = G.tr = G.bl = G.br = "+"; G.h = "-"; G.v = "|"; G.sub = "->";
        G.full = "#"; G.empty = "."; G.dot = "*"; G.off = "o"; G.sep = "|"; G.ell = "~"; G.mu = "u";
        for (k = 0; k < 8; k++) G.spin[k] = "*";
    } else {
        static const char *sp[8] = {"\xC2\xB7", "\xE2\x9C\xA2", "\xE2\x9C\xB6", "\xE2\x9C\xBB", "\xE2\x9C\xBD", "\xE2\x9C\xBB", "\xE2\x9C\xB6", "\xE2\x9C\xA2"};
        G.tl = "\xE2\x95\xAD"; G.tr = "\xE2\x95\xAE"; G.bl = "\xE2\x95\xB0"; G.br = "\xE2\x95\xAF";
        G.h = "\xE2\x94\x80"; G.v = "\xE2\x94\x82"; G.sub = "\xE2\x8E\xBF";  /* ⎿ */
        G.full = "\xE2\x96\x88"; G.empty = "\xE2\x96\x91";
        G.dot = "\xE2\x97\x8F"; G.off = "\xE2\x97\x8B"; G.sep = "\xC2\xB7"; G.ell = "\xE2\x80\xA6"; G.mu = "\xC2\xB5";
        for (k = 0; k < 8; k++) G.spin[k] = sp[k];
    }
}

static int term_rows(void)
{
    const char *e = getenv("RATCHET_ROWS");
    if (e && atoi(e) > 0) return atoi(e);
#if !defined(RATCHET_NO_WINSZ) && defined(TIOCGWINSZ)
    {
        struct winsize ws;
        if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
    }
#endif
    e = getenv("LINES");
    if (e && atoi(e) > 0) return atoi(e);
    return 40;
}

static int term_cols(int forced)
{
    const char *e = getenv("RATCHET_COLS");
    if (forced > 0) return forced;
    if (e && atoi(e) > 0) return atoi(e);
#if !defined(RATCHET_NO_WINSZ) && defined(TIOCGWINSZ)
    {
        struct winsize ws;
        if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    }
#endif
    e = getenv("COLUMNS");
    if (e && atoi(e) > 0) return atoi(e);
    return 100;
}

/* ---------- a line of text that knows how wide it looks ---------- */

typedef struct { char s[1536]; size_t len; int vis; } ln_t;

static int u8vis(const char *t)
{
    int n = 0;
    for (; *t; t++) if (((unsigned char)*t & 0xC0) != 0x80) n++;
    return n;
}

static void ln_esc(ln_t *l, const char *esc)
{
    size_t n = strlen(esc);
    if (l->len + n < sizeof l->s) { memcpy(l->s + l->len, esc, n + 1); l->len += n; }
}

/* add text in a colour, cut to at most maxvis columns (with an ellipsis) */
static void ln_add(ln_t *l, const char *color, const char *txt, int maxvis)
{
    const char *p = txt;
    int v = 0, total = u8vis(txt);
    if (maxvis < 0 || total <= maxvis) maxvis = total;
    else if (maxvis > 0) maxvis--; /* room for the ellipsis */
    ln_esc(l, color);
    while (*p && l->len + 8 < sizeof l->s) {
        if (((unsigned char)*p & 0xC0) != 0x80) {
            if (v == maxvis) break;
            v++;
        }
        l->s[l->len++] = *p++;
    }
    l->s[l->len] = 0;
    l->vis += v;
    if (*p && maxvis < total) { ln_esc(l, G.ell); l->vis++; }
    if (*color) ln_esc(l, C.rst);
}

static void ln_addf(ln_t *l, const char *color, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void ln_addf(ln_t *l, const char *color, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ln_add(l, color, buf, -1);
}

/* cut a finished line to maxvis columns, keeping colour codes intact */
static void ln_clip(ln_t *l, int maxvis)
{
    size_t i = 0;
    int v = 0;
    if (l->vis <= maxvis) return;
    while (i < l->len) {
        unsigned char ch = (unsigned char)l->s[i];
        if (ch == 0x1b && i + 1 < l->len && l->s[i + 1] == '[') {
            i += 2;
            while (i < l->len && !((unsigned char)l->s[i] >= 0x40 && (unsigned char)l->s[i] <= 0x7e)) i++;
            i++;
            continue;
        }
        if ((ch & 0xC0) != 0x80) {
            if (v == maxvis) break;
            v++;
        }
        i++;
    }
    l->len = i;
    l->s[i] = 0;
    l->vis = v;
    ln_esc(l, C.rst);
}

static void ln_pad(ln_t *l, int to)
{
    while (l->vis < to && l->len + 2 < sizeof l->s) { l->s[l->len++] = ' '; l->vis++; }
    l->s[l->len] = 0;
}

static void ln_rep(ln_t *l, const char *color, const char *g, int n)
{
    int k;
    if (n <= 0) return;
    ln_esc(l, color);
    for (k = 0; k < n; k++) { ln_esc(l, g); l->vis++; }
    if (*color) ln_esc(l, C.rst);
}

static void bar(ln_t *l, double v, double max, int width, const char *color)
{
    int fill = max > 0 ? (int)(v / max * width + 0.5) : 0;
    if (fill > width) fill = width;
    if (fill < 0) fill = 0;
    ln_rep(l, color, G.full, fill);
    ln_rep(l, C.frame, G.empty, width - fill);
}

/* ---------- boxes ---------- */

#define MAXROWS 12
typedef struct { ln_t row[MAXROWS]; int n; } body_t;

static ln_t *row(body_t *b) { ln_t *l = &b->row[b->n < MAXROWS - 1 ? b->n++ : b->n]; memset(l, 0, sizeof *l); return l; }

/* turn a body into box lines of total width w; frame colour fc */
static int boxify(const char *title, const char *right, const body_t *b, int w, const char *fc, ln_t *out)
{
    int k, n = 0, inner = w - 4;
    ln_t *l = &out[n++];
    memset(l, 0, sizeof *l);
    ln_add(l, fc, G.tl, -1);
    ln_add(l, fc, G.h, -1);
    if (title) { ln_add(l, "", " ", -1); ln_add(l, C.bold, title, -1); ln_add(l, "", " ", -1); }
    ln_rep(l, fc, G.h, w - 1 - l->vis - (right ? u8vis(right) + 3 : 0));
    if (right) { ln_add(l, "", " ", -1); ln_add(l, C.dim, right, -1); ln_add(l, "", " ", -1); ln_add(l, fc, G.h, -1); }
    ln_add(l, fc, G.tr, -1);
    for (k = 0; k < b->n; k++) {
        l = &out[n++];
        memset(l, 0, sizeof *l);
        ln_add(l, fc, G.v, -1);
        ln_add(l, "", " ", -1);
        {
            ln_t r = b->row[k];
            ln_clip(&r, inner);
            ln_esc(l, r.s);
            l->vis += r.vis;
        }
        ln_pad(l, 2 + inner);
        ln_add(l, "", " ", -1);
        ln_add(l, fc, G.v, -1);
    }
    l = &out[n++];
    memset(l, 0, sizeof *l);
    ln_add(l, fc, G.bl, -1);
    ln_rep(l, fc, G.h, w - 2);
    ln_add(l, fc, G.br, -1);
    return n;
}

static void emit(const ln_t *l) { printf("%s\033[K\n", l->s); }

static void emit_pair(const ln_t *a, int na, int wa, const ln_t *b, int nb)
{
    int k, n = na > nb ? na : nb;
    for (k = 0; k < n; k++) {
        if (k < na) printf("%s", a[k].s);
        else printf("%*s", wa, "");
        if (k < nb) printf("%s", b[k].s);
        printf("\033[K\n");
    }
}

static void thousands(char *out, size_t sz, unsigned long long v)
{
    char tmp[32];
    int n, i, j = 0;
    n = snprintf(tmp, sizeof tmp, "%llu", v);
    for (i = 0; i < n && (size_t)j + 2 < sz; i++) {
        if (i && (n - i) % 3 == 0) out[j++] = ',';
        out[j++] = tmp[i];
    }
    out[j] = 0;
}

static const char *log_color(const char *m)
{
    if (!strncmp(m, "REJECTED", 8) || !strncmp(m, "DENIED", 6) || strstr(m, "refused") || strstr(m, "damaged")) return C.red;
    if (!strncmp(m, "NEAR MISS", 9) || strstr(m, "silent") || strstr(m, "no command") || strstr(m, "requested")) return C.yellow;
    if (!strncmp(m, "loaded", 6) || !strncmp(m, "restored", 8) || !strncmp(m, "removed", 7)) return C.green;
    return C.cyan;
}

/* "label    bar  value unit", then the reason under it: "╰ by <rule>" */
static void speed_row(body_t *b, const char *label, double v, const char *vcolor, int bw, int inner,
                      const char *tail_dim, const char *tail, const char *tail_color)
{
    ln_t *l = row(b);
    ln_add(l, C.white, label, -1);
    ln_pad(l, 15);
    bar(l, v, MAX_SPEED, bw, vcolor);
    ln_addf(l, C.bold, "  %5.0f", v);
    ln_add(l, C.dim, " mm/s", -1);
    if (!tail) return;
    l = row(b);
    ln_pad(l, 15);
    ln_add(l, C.frame, G.sub, -1);
    ln_add(l, "", " ", -1);
    if (*tail_dim) { ln_add(l, C.dim, tail_dim, -1); ln_add(l, "", " ", -1); }
    ln_add(l, tail_color, tail, inner - l->vis);
}

static void pill(ln_t *l, int on, const char *on_color, const char *text)
{
    ln_add(l, on ? on_color : C.frame, on ? G.dot : G.off, -1);
    ln_add(l, "", " ", -1);
    ln_add(l, on ? C.white : C.dim, text, -1);
}

int main(int argc, char **argv)
{
    const char *gate = getenv("RATCHET_GATE") ? getenv("RATCHET_GATE") : RT_DEFAULT_GATE;
    const char *motor = DEFAULT_MOTOR;
    static char resp[16384], logbuf[16384];
    static ln_t out_a[MAXROWS + 2], out_b[MAXROWS + 2];
    char req[256], logs[NLOG][170], logt[NLOG][12], byname[80] = "";
    double person = -1, target = -1, last = now_s(), speed_ask = 1800, started = last;
    unsigned flags = 0, log_seen = 0, frame = 0;
    int operator_on = 1, k, nlogs = 0, quit = 0, forced_w = 0, last_w = 0;

    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--gate") && k + 1 < argc) gate = argv[++k];
        else if (!strcmp(argv[k], "--motor") && k + 1 < argc) motor = argv[++k];
        else if (!strcmp(argv[k], "--speed") && k + 1 < argc) speed_ask = atof(argv[++k]);
        else if (!strcmp(argv[k], "--width") && k + 1 < argc) forced_w = atoi(argv[++k]);
        else { fprintf(stderr, "usage: ratchet-console [--gate PATH] [--motor PATH] [--speed MM_S] [--width COLS]\n"); return 2; }
    }
    memset(logs, 0, sizeof logs);
    memset(logt, 0, sizeof logt);
    setup_look();
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);  /* one write per frame */
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_alarm;          /* no SA_RESTART: the alarm interrupts a blocked request */
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, NULL);
    }
    raw_mode();
    printf("\033[2J\033[?25l");

    while (!quit) {
        double t = now_s(), dt = t - last, drive = 0;
        char c, num[32];
        int gate_ok, W, inner, bw, side, wa, logrows, subtitle;
        unsigned long long trips = 0, cap = 0;
        body_t b;
        ln_t *l;
        last = t;
        frame++;

        while (read(0, &c, 1) == 1) {
            switch (c) {
            case 'w': if (person < 0) person = 12000; target = 600; break;
            case 'a': if (person < 0) person = 600; target = 12000; break;
            case 's': person = 900; target = 900; break;
            case 'n': person = -1; target = -1; break;
            case 'r': flags ^= RT_FLAG_RAIN; break;
            case 't': flags ^= RT_FLAG_NIGHT; break;
            case 'o': operator_on = !operator_on; break;
            case 'q': quit = 1; break;
            default: break;
            }
        }
        /* the person walks at 1.2 m/s toward the target */
        if (person >= 0 && target >= 0 && person != target) {
            double step = 1200 * dt;
            if (person < target) person = person + step > target ? target : person + step;
            else person = person - step < target ? target : person - step;
            if (person >= 12000 && target >= 12000) { person = -1; target = -1; }
        }

        if (person < 0) snprintf(req, sizeof req, "SENSE person_mm=none flags=%u", flags);
        else snprintf(req, sizeof req, "SENSE person_mm=%u flags=%u", (unsigned)person, flags);
        gate_ok = ask_gate(gate, req, resp, sizeof resp) == 0 && !strncmp(resp, "OK", 2);
        snprintf(req, sizeof req, "CMD %u", operator_on ? (unsigned)speed_ask : 0u);
        if (gate_ok) ask_gate(gate, req, resp, sizeof resp);
        if (gate_ok) gate_ok = ask_gate(gate, "DASH", resp, sizeof resp) == 0 && !strncmp(resp, "OK", 2);
        motor_get(motor, &drive, &trips);

        if (gate_ok) {
            char *by = strstr(resp, "\nby=");
            unsigned ls = (unsigned)field(resp, " log=");
            cap = field(resp, "cap=");
            if (by) { snprintf(byname, sizeof byname, "%s", by + 4); byname[strcspn(byname, "\n")] = 0; }
            if (ls != log_seen) {
                char lr[32], *line, stamp[12];
                time_t wall = time(NULL);
                strftime(stamp, sizeof stamp, "%H:%M:%S", localtime(&wall));
                snprintf(lr, sizeof lr, "LOG %u", log_seen);
                if (ask_gate(gate, lr, logbuf, sizeof logbuf) == 0) {
                    line = strchr(logbuf, '\n');
                    while (line && *++line) {
                        char *e = strchr(line, '\n');
                        if (e) *e = 0;
                        memmove(logs[0], logs[1], sizeof logs[0] * (NLOG - 1));
                        memmove(logt[0], logt[1], sizeof logt[0] * (NLOG - 1));
                        snprintf(logs[NLOG - 1], sizeof logs[0], "%s", strchr(line, ' ') ? strchr(line, ' ') + 1 : line);
                        snprintf(logt[NLOG - 1], sizeof logt[0], "%s", stamp);
                        if (nlogs < NLOG) nlogs++;
                        line = e;
                    }
                }
                log_seen = ls;
            }
        }

        /* ---- layout ---- */
        /* stay one column short of the edge: writing the last column makes
           some terminals wrap early */
        W = term_cols(forced_w) - (forced_w ? 0 : 1);
        if (W > 120) W = 120;
        if (W < 60) W = 60;
        if (W != last_w) { printf("\033[2J"); last_w = W; }
        inner = W - 4;
        bw = inner - 15 - 13;           /* bar width: label, bar, "  1800 mm/s" */
        if (bw > 72) bw = 72;
        if (bw < 14) bw = 14;
        side = W >= 96;
        /* fit the height: the gate log gives up rows first, then the subtitle */
        {
            int H = term_rows(), spare;
            int fixed = 4                                     /* header */
                      + 7 + (operator_on ? 0 : 1) + (gate_ok ? 0 : 2) /* speeds */
                      + (side ? 6 : 11)                       /* person + rules */
                      + 2                                     /* log frame */
                      + (W < 89 ? 2 : 1)                      /* key hints */
                      + 1;                                    /* the cursor's line */
            logrows = H - fixed;
            if (logrows > NLOG) logrows = NLOG;
            if (logrows < 2) logrows = 2;
            spare = H - fixed - logrows;
            subtitle = spare >= 0;
        }

        printf("\033[?2026h\033[H");     /* synchronized update: no tearing where supported */

        /* header: title on the left, gate status on the right */
        b.n = 0;
        l = row(&b);
        ln_add(l, C.accent, gate_ok ? G.spin[(frame / 3) % 8] : G.spin[3], -1);
        ln_add(l, "", " ", -1);
        ln_add(l, C.bold, "Ratchet", -1);
        ln_add(l, C.dim, "  tighten-only safety gate", -1);
        if (gate_ok) {
            ln_pad(l, inner - 14);
            ln_add(l, C.green, G.dot, -1);
            ln_add(l, C.green, " gate running", -1);
        } else {
            ln_pad(l, inner - 21);
            ln_add(l, C.alarm, " GATE NOT RESPONDING ", -1);
        }
        if (subtitle) {
            l = row(&b);
            ln_add(l, C.dim, "  plays the operator and the person sensor", inner - 16);
        } else {
            ln_add(l, "", "", -1);
        }
        if (subtitle) {
            int up = (int)(t - started);
            char ut[24];
            snprintf(ut, sizeof ut, "up %02d:%02d:%02d", up / 3600, up / 60 % 60, up % 60);
            ln_pad(l, inner - u8vis(ut));
            ln_add(l, C.dim, ut, -1);
        }
        k = boxify(NULL, NULL, &b, W, gate_ok ? C.accent : C.red, out_a);
        { int i; for (i = 0; i < k; i++) emit(&out_a[i]); }

        /* speeds */
        b.n = 0;
        if (!gate_ok) {
            l = row(&b);
            ln_add(l, C.alarm, " GATE NOT RESPONDING ", -1);
            ln_add(l, C.red, "  the drive's watchdog stops the machine", inner - l->vis);
            row(&b);
        }
        speed_row(&b, "Operator asks", operator_on ? speed_ask : 0, C.white, bw, inner,
                  "", operator_on ? NULL : "operator idle", C.dim);
        if (gate_ok) {
            speed_row(&b, "Gate allows", (double)cap, cap < MAX_SPEED ? C.yellow : C.green, bw, inner,
                      "by", byname, cap < MAX_SPEED ? C.yellow : C.green);
        } else {
            l = row(&b);
            ln_add(l, C.white, "Gate allows", -1);
            ln_pad(l, 15);
            ln_add(l, C.red, "(no answer)", -1);
        }
        thousands(num, sizeof num, trips);
        speed_row(&b, "Drive speed", drive, C.cyan, bw, inner, "watchdog stops so far:", num, trips ? C.yellow : C.white);
        k = boxify("Speeds", "mm/s, factory max 2000", &b, W, gate_ok ? C.frame : C.red, out_a);
        { int i; for (i = 0; i < k; i++) emit(&out_a[i]); }

        /* person and rules: side by side when wide, stacked when narrow */
        {
            int wa_in, wb, nb, na, pbw, i;
            body_t pb, rb;
            wa = side ? W / 2 : W;
            wb = side ? W - wa : W;
            wa_in = wa - 4;

            pb.n = 0;
            l = row(&pb);
            ln_add(l, C.white, "Distance", -1);
            ln_pad(l, 10);
            pbw = wa_in - 10 - 9;
            if (pbw > 30) pbw = 30;
            if (person < 0) {
                bar(l, 0, FAR_MM, pbw, "");
                ln_add(l, C.dim, "  nobody", -1);
            } else {
                bar(l, FAR_MM - person, FAR_MM, pbw, person < DANGER_MM ? C.red : C.magenta);
                ln_addf(l, person < DANGER_MM ? C.red : C.bold, " %5.1f", person / 1000);
                ln_add(l, C.dim, " m", -1);
            }
            l = row(&pb);
            ln_pad(l, 10);
            if (person >= 0 && person < DANGER_MM) ln_add(l, C.red, "inside 1.5 m: close to the machine", wa_in - 10);
            else if (person >= 0) ln_add(l, C.dim, "walking at 1.2 m/s", wa_in - 10);
            else ln_add(l, C.dim, "no one near the machine", wa_in - 10);
            l = row(&pb);
            ln_add(l, C.white, "Tags", -1);
            ln_pad(l, 10);
            pill(l, (flags & RT_FLAG_RAIN) != 0, C.cyan, "rain");
            ln_add(l, "", "  ", -1);
            pill(l, (flags & RT_FLAG_NIGHT) != 0, C.magenta, "night");
            ln_add(l, "", "  ", -1);
            pill(l, !operator_on, C.yellow, "operator idle");
            if (side) { l = row(&pb); }
            na = boxify("Person", "red under 1.5 m", &pb, wa, C.frame, out_a);

            rb.n = 0;
            if (gate_ok) {
                char nchk[32];
                l = row(&rb);
                ln_add(l, C.white, "Loaded", -1);
                ln_pad(l, 13);
                ln_addf(l, C.bold, "%llu", field(resp, "rules="));
                ln_add(l, C.dim, " rules in force", -1);
                l = row(&rb);
                ln_add(l, C.white, "Near misses", -1);
                ln_pad(l, 13);
                ln_addf(l, field(resp, " nm=") ? C.yellow : C.bold, "%llu", field(resp, " nm="));
                ln_add(l, C.dim, " in the last hour", -1);
                l = row(&rb);
                ln_add(l, C.white, "Check time", -1);
                ln_pad(l, 13);
                ln_add(l, C.dim, "last ", -1);
                ln_addf(l, C.bold, "%.2f", field(resp, "last_ns=") / 1000.0);
                ln_addf(l, C.dim, " %ss  p99 ", G.mu);
                ln_addf(l, C.bold, "%.2f", field(resp, "p99_ns=") / 1000.0);
                ln_addf(l, C.dim, " %ss", G.mu);
                l = row(&rb);
                ln_pad(l, 13);
                ln_add(l, C.dim, "max ", -1);
                ln_addf(l, C.bold, "%.2f", field(resp, "max_ns=") / 1000.0);
                ln_addf(l, C.dim, " %ss  ", G.mu);
                thousands(nchk, sizeof nchk, field(resp, " n="));
                ln_add(l, C.bold, nchk, -1);
                ln_add(l, C.dim, " checks", -1);
            } else {
                l = row(&rb);
                ln_add(l, C.red, "no answer from the gate", -1);
                l = row(&rb);
                ln_add(l, C.dim, "the drive stops on its own watchdog", wb - 4);
                l = row(&rb);
                l = row(&rb);
            }
            nb = boxify("Rules", "all rules, this machine", &rb, wb, C.frame, out_b);

            if (side) emit_pair(out_a, na, wa, out_b, nb);
            else { for (i = 0; i < na; i++) emit(&out_a[i]); for (i = 0; i < nb; i++) emit(&out_b[i]); }
        }

        /* gate log */
        b.n = 0;
        for (k = NLOG - (nlogs < logrows ? nlogs : logrows); k < NLOG; k++) {
            l = row(&b);
            ln_add(l, C.dim, logt[k], -1);
            ln_add(l, "", "  ", -1);
            ln_add(l, log_color(logs[k]), G.dot, -1);
            ln_add(l, "", " ", -1);
            ln_add(l, k == NLOG - 1 ? C.bold : C.white, logs[k], inner - l->vis);
        }
        if (!nlogs) { l = row(&b); ln_add(l, C.dim, gate_ok ? "no gate events yet" : "waiting for the gate", -1); }
        while (b.n < logrows) row(&b);
        k = boxify("Gate log", "newest last", &b, W, C.frame, out_a);
        { int i; for (i = 0; i < k; i++) emit(&out_a[i]); }

        /* key hints, wrapped to the width */
        {
            static const char *keys[][2] = {{"w", "walk in"}, {"a", "walk away"}, {"s", "surprise"}, {"n", "nobody"},
                                            {"r", "rain"}, {"t", "night"}, {"o", "operator"}, {"q", "quit"}};
            ln_t f;
            memset(&f, 0, sizeof f);
            ln_add(&f, "", " ", -1);
            for (k = 0; k < 8; k++) {
                int need = 1 + 1 + u8vis(keys[k][1]) + (k ? 3 : 0);
                if (f.vis + need > W - 1) { emit(&f); memset(&f, 0, sizeof f); ln_add(&f, "", " ", -1); }
                else if (k) { ln_add(&f, C.frame, " ", -1); ln_add(&f, C.frame, G.sep, -1); ln_add(&f, "", " ", -1); }
                ln_add(&f, C.accent, keys[k][0], -1);
                ln_add(&f, "", " ", -1);
                ln_add(&f, C.dim, keys[k][1], -1);
            }
            emit(&f);
        }
        printf("\033[J\033[?2026l");
        fflush(stdout);
        sleep_ms(50);
    }
    return 0;
}
