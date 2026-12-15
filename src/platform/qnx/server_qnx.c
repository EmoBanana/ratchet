/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * server_qnx.c - ratchetd on QNX 8.0.
 *
 *   - /dev/ratchet is a resource manager. A client opens it, write()s one
 *     request line, read()s the answer. Each write()/read() is a QNX
 *     message (MsgSend) handled by this process; the client never touches
 *     the gate's memory.
 *   - The control loop is a periodic timer that delivers a pulse to the
 *     same channel at a high priority, so every tick runs in the same
 *     thread as requests: no locks, and a tick never sees half a request.
 *   - The tick thread runs SCHED_FIFO. Requests are handled at the
 *     priority of the client that sent them (QNX priority inheritance), so
 *     a low-priority AI process can't hold up the control loop for long.
 *   - After setup the process gives up the abilities it no longer needs
 *     (spawn, fork, physical memory, interrupts, I/O privileges, changing
 *     user ids, adding more pathnames) and locks them, so a bug in rule
 *     handling can't be turned into those.
 *
 * Built only with qcc for QNX (see qnx/Makefile). NOT compiled or run in
 * the development container: see docs/QNX_BUILD.md for what to check.
 */
#ifdef __QNX__

struct rt_ocb;
#define IOFUNC_OCB_T struct rt_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/server.h"

#ifdef RATCHET_HAM
#include <ha/ham.h>
#endif

#define PULSE_TICK (_PULSE_CODE_MINAVAIL + 1)

#ifdef RATCHET_HAM
/* QNX's High Availability Manager. When it runs, the gate registers itself:
 * HAM restarts the gate with the same command line if it dies, and kills it
 * if its heartbeat stops for HAM_MISS_HIGH beats, so a gate that hangs is
 * restarted too. The drive's own watchdog has stopped the machine long
 * before (200 ms). HAM refuses heartbeat periods under one second (EINVAL,
 * QNX 8.0 HAM 0.0.2). The name is the one ratchet-ham uses, whose entry
 * this replaces. */
#define HAM_NAME      "ratchetd"
#define HAM_BEAT_MS   1000
#define HAM_MISS_LOW  1
#define HAM_MISS_HIGH 2
static unsigned hb_every, hb_count;

static void ham_register(const rt_server_cfg_t *cfg)
{
    char line[1024];
    size_t n = 0;
    int k;
    ham_entity_t *e;
    ham_condition_t *dead, *hung;

    for (k = 0; cfg->argv && cfg->argv[k]; k++) {
        size_t len = strlen(cfg->argv[k]);
        if (strchr(cfg->argv[k], ' ') || n + len + 2 > sizeof line) {
            fprintf(stderr, "ratchetd: not registered with HAM: its command line has spaces or is too long\n");
            return;
        }
        if (k) line[n++] = ' ';
        memcpy(line + n, cfg->argv[k], len + 1);
        n += len;
    }
    if (!n || line[0] != '/') {
        fprintf(stderr, "ratchetd: not registered with HAM: start it with a full path so HAM can restart it\n");
        return;
    }
    ham_detach_name(0, HAM_NAME, 0);   /* the entry of the gate before, or ratchet-ham's */
    errno = 0;
    if ((e = ham_attach_self(HAM_NAME, HAM_BEAT_MS * 1000000ull, HAM_MISS_LOW, HAM_MISS_HIGH, 0)) == NULL) {
        fprintf(stderr, "ratchetd: not registered with HAM (%s)\n", errno == ENOENT ? "HAM is not running" : strerror(errno));
        return;
    }
    dead = ham_condition(e, CONDDEATH, "died", 0);
    hung = ham_condition(e, CONDHBEATMISSEDHIGH, "hung", 0);
    if (!dead || !ham_action_restart(dead, "restart", line, 0) ||
        !hung || !ham_action_notify_signal(hung, "kill", 0, getpid(), SIGKILL, 0, 0, 0)) {
        fprintf(stderr, "ratchetd: HAM did not take the restart and heartbeat rules (%s)\n", strerror(errno));
        ham_detach_self(e, 0);
        return;
    }
    hb_every = cfg->tick_hz * HAM_BEAT_MS / 1000;
    fprintf(stderr, "ratchetd: HAM restarts the gate if it dies, and if it hangs for %d s\n",
            HAM_BEAT_MS * HAM_MISS_HIGH / 1000);
    ham_condition_handle_free(dead);
    ham_condition_handle_free(hung);
    ham_entity_handle_free(e);
}
#endif

typedef struct rt_ocb {
    iofunc_ocb_t hdr;     /* must be first */
    char  *req;
    size_t req_len;
    char  *resp;
    size_t resp_len, resp_off;
} rt_ocb_t;

static rt_gate_t      *G;
static rt_motor_if_t  *MI;
static rt_world_t      W;
static char           *RESP;
static int             VERBOSE;

static rt_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp; (void)attr;
    return calloc(1, sizeof(rt_ocb_t));
}

static void ocb_free(rt_ocb_t *ocb)
{
    free(ocb->req);
    free(ocb->resp);
    free(ocb);
}

static iofunc_funcs_t ocb_funcs = { _IOFUNC_NFUNCS, ocb_calloc, ocb_free };
static iofunc_mount_t mountpoint = { .funcs = &ocb_funcs };

static void answer(rt_ocb_t *ocb, uint64_t now)
{
    rt_peer_t peer = {0, RT_ORIGIN_SITE};
    size_t n = rt_proto_handle(G, &W, &peer, ocb->req, RESP, RT_PROTO_MAX_RESP, now);
    free(ocb->resp);
    ocb->resp = malloc(n ? n : 1);
    if (ocb->resp) memcpy(ocb->resp, RESP, n);
    ocb->resp_len = ocb->resp ? n : 0;
    ocb->resp_off = 0;
    if (VERBOSE) fprintf(stderr, "> %.60s\n", ocb->req);
    if (!strncmp(ocb->req, "CMD", 3)) rt_server_tick(G, MI, &W, now);
    ocb->req_len = 0;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, rt_ocb_t *ocb)
{
    int status;
    size_t nbytes;
    char *nl;

    if ((status = iofunc_write_verify(ctp, msg, &ocb->hdr, NULL)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (ocb->req_len + nbytes > RT_PROTO_MAX_REQ + 2) return E2BIG;
    {
        char *nr = realloc(ocb->req, ocb->req_len + nbytes + 1);
        if (!nr) return ENOMEM;
        ocb->req = nr;
    }
    if (resmgr_msgget(ctp, ocb->req + ocb->req_len, nbytes, sizeof(msg->i)) == -1) return errno;
    ocb->req_len += nbytes;
    ocb->req[ocb->req_len] = 0;
    if ((nl = strchr(ocb->req, '\n')) != NULL) {
        *nl = 0;
        answer(ocb, rt_now_ns());
    }
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, rt_ocb_t *ocb)
{
    int status;
    size_t nbytes, left;

    if ((status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    nbytes = _IO_READ_GET_NBYTES(msg);
    left = ocb->resp ? ocb->resp_len - ocb->resp_off : 0;
    if (nbytes > left) nbytes = left;
    _IO_SET_READ_NBYTES(ctp, nbytes);
    if (nbytes == 0) return _RESMGR_NPARTS(0);   /* end of the answer */
    SETIOV(ctp->iov, ocb->resp + ocb->resp_off, nbytes);
    ocb->resp_off += nbytes;
    return _RESMGR_NPARTS(1);
}

static int on_tick(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    rt_server_tick(G, MI, &W, rt_now_ns());
#ifdef RATCHET_HAM
    if (hb_every && ++hb_count >= hb_every) { hb_count = 0; ham_heartbeat(); }
#endif
    return 0;
}

static void drop_abilities(void)
{
    /* Deny and lock everything the gate never needs after start-up. */
    int r = procmgr_ability(0,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SPAWN,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_FORK,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_IO,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_INTERRUPT,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_MEM_PHYS,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETUID,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_SETGID,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_PATHSPACE,
        PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | PROCMGR_AID_TRACE,
        PROCMGR_AID_EOL);
    if (r != EOK) fprintf(stderr, "ratchetd: could not drop abilities (%s); continuing\n", strerror(r));
    else fprintf(stderr, "ratchetd: dropped spawn, fork, I/O, interrupt, physical memory, setuid/gid, pathspace and trace abilities\n");
}

int rt_server_run(rt_gate_t *g, rt_motor_if_t *mi, const rt_server_cfg_t *cfg)
{
    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;
    resmgr_attr_t rattr;
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    struct sigevent ev;
    struct itimerspec its;
    timer_t timer;
    int coid, code;
    struct sched_param sp;
    uint64_t period_ns = 1000000000ull / cfg->tick_hz;

    G = g;
    MI = mi;
    VERBOSE = cfg->verbose;
    W.platform = "qnx";
    W.tick_hz = cfg->tick_hz;
    RESP = malloc(RT_PROTO_MAX_RESP);
    if (!RESP) return 1;

    if ((dpp = dispatch_create_channel(-1, 0)) == NULL) { perror("dispatch_create_channel"); return 1; }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = RT_PROTO_MAX_REQ + 1024;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofuncs.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);
    attr.mount = &mountpoint;
    if (resmgr_attach(dpp, &rattr, cfg->listen_path, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) {
        perror("resmgr_attach");
        return 1;
    }

    /* periodic tick, delivered as a pulse at the tick priority */
    code = pulse_attach(dpp, 0, PULSE_TICK, on_tick, NULL);
    if (code == -1) { perror("pulse_attach"); return 1; }
    coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (coid == -1) { perror("message_connect"); return 1; }
    SIGEV_PULSE_INIT(&ev, coid, cfg->priority, PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &timer) == -1) { perror("timer_create"); return 1; }
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = (long)period_ns;
    its.it_interval = its.it_value;
    timer_settime(timer, 0, &its, NULL);

    sp.sched_priority = cfg->priority;
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "ratchetd: could not set SCHED_FIFO priority %d\n", cfg->priority);

#ifdef RATCHET_HAM
    ham_register(cfg);
#endif

    drop_abilities();
    fprintf(stderr, "ratchetd: %s serving %s, tick %u Hz at priority %d\n", g->machine_id, cfg->listen_path, cfg->tick_hz, cfg->priority);

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
    return 0;
}

#endif /* __QNX__ */
