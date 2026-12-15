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
 */
#include "client.h"
#include "ratchet/ctx.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNX__
#define DEFAULT_MOTOR "/dev/motor0"
#else
#define DEFAULT_MOTOR "/tmp/ratchet-motor.sock"
#endif

static struct termios saved;
static int raw_on;

static void restore(void)
{
    if (raw_on) tcsetattr(0, TCSANOW, &saved);
    printf("\033[?25h\n");
    fflush(stdout);
}

static void on_signal(int s) { (void)s; restore(); _exit(0); }

static void raw_mode(void)
{
    struct termios t;
    /* never block on the keyboard, even when keys come from a pipe */
    fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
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

static void bar(double v, double max, int width, const char *color)
{
    int k, fill = max > 0 ? (int)(v / max * width + 0.5) : 0;
    if (fill > width) fill = width;
    if (fill < 0) fill = 0;
    printf("%s", color);
    for (k = 0; k < fill; k++) printf("█");
    printf("\033[0m\033[2m");
    for (; k < width; k++) printf("·");
    printf("\033[0m");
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

int main(int argc, char **argv)
{
    const char *gate = getenv("RATCHET_GATE") ? getenv("RATCHET_GATE") : RT_DEFAULT_GATE;
    const char *motor = DEFAULT_MOTOR;
    static char resp[16384], logbuf[16384];
    char req[256], logs[6][170], byname[80] = "";
    double person = -1, target = -1, last = now_s(), speed_ask = 1800;
    unsigned flags = 0, log_seen = 0;
    int operator_on = 1, k, nlogs = 0, quit = 0;

    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--gate") && k + 1 < argc) gate = argv[++k];
        else if (!strcmp(argv[k], "--motor") && k + 1 < argc) motor = argv[++k];
        else if (!strcmp(argv[k], "--speed") && k + 1 < argc) speed_ask = atof(argv[++k]);
        else { fprintf(stderr, "usage: ratchet-console [--gate PATH] [--motor PATH] [--speed MM_S]\n"); return 2; }
    }
    memset(logs, 0, sizeof logs);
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
        double t = now_s(), dt = t - last;
        char c;
        int gate_ok;
        double drive = 0;
        unsigned long long trips = 0;
        last = t;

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
            if (by) { snprintf(byname, sizeof byname, "%s", by + 4); byname[strcspn(byname, "\n")] = 0; }
            if (ls != log_seen) {
                char lr[32], *line;
                snprintf(lr, sizeof lr, "LOG %u", log_seen);
                if (ask_gate(gate, lr, logbuf, sizeof logbuf) == 0) {
                    line = strchr(logbuf, '\n');
                    while (line && *++line) {
                        char *e = strchr(line, '\n');
                        if (e) *e = 0;
                        memmove(logs[0], logs[1], sizeof logs[0] * 5);
                        snprintf(logs[5], sizeof logs[5], "%s", strchr(line, ' ') ? strchr(line, ' ') + 1 : line);
                        if (nlogs < 6) nlogs++;
                        line = e;
                    }
                }
                log_seen = ls;
            }
        }

        printf("\033[H");
        printf("\033[1m RATCHET \033[0m tighten-only safety gate        %s\033[K\n\n",
               gate_ok ? "\033[32mgate running\033[0m" : "\033[41;97m GATE NOT RESPONDING \033[0m  the drive's watchdog stops the machine");
        printf(" Operator asks  ");
        bar(operator_on ? speed_ask : 0, 2000, 40, "\033[37m");
        printf(" %5.0f mm/s\033[K\n", operator_on ? speed_ask : 0);
        if (gate_ok) {
            unsigned long long cap = field(resp, "cap=");
            printf(" Gate allows    ");
            bar((double)cap, 2000, 40, cap < 2000 ? "\033[33m" : "\033[32m");
            printf(" %5llu mm/s  \033[2mby\033[0m %s\033[K\n", cap, byname);
        } else {
            printf(" Gate allows    \033[2m(no answer)\033[0m\033[K\n");
        }
        printf(" Drive speed    ");
        bar(drive, 2000, 40, "\033[36m");
        printf(" %5.0f mm/s  \033[2mwatchdog stops so far: %llu\033[0m\033[K\n", drive, trips);
        printf(" Person         ");
        if (person < 0) { bar(0, 12000, 40, ""); printf("  nobody\033[K\n"); }
        else { bar(12000 - person, 12000, 40, person < 1500 ? "\033[31m" : "\033[35m"); printf(" %5.1f m\033[K\n", person / 1000); }
        printf("                %s%s%s\033[K\n\n", flags & RT_FLAG_RAIN ? "[rain] " : "", flags & RT_FLAG_NIGHT ? "[night] " : "",
               operator_on ? "" : "[operator idle]");
        if (gate_ok) {
            printf(" Rules loaded: %llu     near misses in the last hour: %llu\033[K\n", field(resp, "rules="), field(resp, " nm="));
            printf(" Rule check time (all rules, this machine):  last %.2f us   p99 %.2f us   max %.2f us   checks %llu\033[K\n",
                   field(resp, "last_ns=") / 1000.0, field(resp, "p99_ns=") / 1000.0, field(resp, "max_ns=") / 1000.0, field(resp, " n="));
        } else {
            printf("\033[K\n\033[K\n");
        }
        printf("\n \033[1mGate log\033[0m\033[K\n");
        for (k = 6 - nlogs; k < 6; k++) printf("   %.110s\033[K\n", logs[k]);
        printf("\n \033[2mkeys: w walk in  a walk away  s surprise  n nobody  r rain  t night  o operator  q quit\033[0m\033[K\n");
        fflush(stdout);
        sleep_ms(50);
    }
    return 0;
}
