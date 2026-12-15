/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * ratchet-motor (QNX build) - the simulated drive as a resource manager at
 * /dev/motor0, standing in for a real motor driver.
 *
 *   devctl(DCMD_RT_MOTOR_SET)  setpoint in, measured state out. Only a
 *                              client that opened the device for writing may
 *                              do this, and only the device's owner (the
 *                              gate's user id, --owner-uid) may open it for
 *                              writing: mode 0644.
 *   read()                     "OK <speed> <pos_mm> <trips> <setpoint>\n" for
 *                              anyone (the console reads it).
 *   watchdog                   a 100 Hz timer pulse steps the model; with no
 *                              setpoint for --watchdog-ms the drive brakes
 *                              to a stop by itself.
 *   --i2c /dev/i2cN            the motor is not simulated here but behind a
 *                              motor-controller chip on an I2C bus, reached
 *                              with the standard I2C devctls (see
 *                              i2c_motor_chip.c); the chip runs the watchdog.
 *
 * Built only with qcc for QNX; NOT compiled or run in the development
 * container. See docs/QNX_BUILD.md.
 */
#ifdef __QNX__
struct mo_ocb;
#define IOFUNC_OCB_T struct mo_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ratchet/gate.h"
#include "ratchet/i2c_motor.h"
#include "ratchet/motor.h"
#include "ratchet/qnx_motor_msg.h"

#define PULSE_STEP (_PULSE_CODE_MINAVAIL + 2)

typedef struct mo_ocb { iofunc_ocb_t hdr; char text[96]; size_t len, off; int filled; } mo_ocb_t;

static rt_motor_sim_t M;   /* the motor, or the chip's last status with --i2c */
static int I2C = -1;       /* the I2C bus to the motor-controller chip */

static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* one I2C exchange with the chip: a COMMAND (when cmd) or the STATUS
 * register number, then read STATUS back into M */
static int chip_xfer(int cmd, uint32_t speed, uint32_t force)
{
    struct { i2c_sendrecv_t h; uint8_t d[RT_I2C_MOTOR_STATUS_LEN]; } x;
    memset(&x, 0, sizeof x);
    x.h.slave.addr = RT_I2C_MOTOR_ADDR;
    x.h.slave.fmt = I2C_ADDRFMT_7BIT;
    x.h.recv_len = RT_I2C_MOTOR_STATUS_LEN;
    x.h.stop = 1;
    if (speed > 0xffff) speed = 0xffff;
    if (force > 0xffff) force = 0xffff;
    if (cmd) {
        x.d[0] = RT_I2C_MOTOR_COMMAND;
        x.d[1] = (uint8_t)speed; x.d[2] = (uint8_t)(speed >> 8);
        x.d[3] = (uint8_t)force; x.d[4] = (uint8_t)(force >> 8);
        x.h.send_len = 5;
    } else {
        x.d[0] = RT_I2C_MOTOR_STATUS;
        x.h.send_len = 1;
    }
    if (devctl(I2C, DCMD_I2C_SENDRECV, &x, sizeof x, NULL) != EOK) return -1;
    M.speed = get32(x.d) / 10.0;
    M.pos_mm = get32(x.d + 4);
    M.trips = get32(x.d + 8);
    M.setpoint = get32(x.d + 12);
    return 0;
}

static mo_ocb_t *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr) { (void)ctp; (void)attr; return calloc(1, sizeof(mo_ocb_t)); }
static void ocb_free(mo_ocb_t *o) { free(o); }
static iofunc_funcs_t ocb_funcs = { _IOFUNC_NFUNCS, ocb_calloc, ocb_free };
static iofunc_mount_t mountpoint = { .funcs = &ocb_funcs };

static int io_read(resmgr_context_t *ctp, io_read_t *msg, mo_ocb_t *ocb)
{
    int status;
    size_t n;
    if ((status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL)) != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (!ocb->filled) {
        if (I2C >= 0 && chip_xfer(0, 0, 0)) return EIO;
        ocb->len = (size_t)snprintf(ocb->text, sizeof ocb->text, "OK %.1f %.0f %llu %.0f\n",
                                    M.speed, M.pos_mm, (unsigned long long)M.trips, M.setpoint);
        ocb->filled = 1;
    }
    n = _IO_READ_GET_NBYTES(msg);
    if (n > ocb->len - ocb->off) n = ocb->len - ocb->off;
    _IO_SET_READ_NBYTES(ctp, n);
    if (!n) return _RESMGR_NPARTS(0);
    SETIOV(ctp->iov, ocb->text + ocb->off, n);
    ocb->off += n;
    return _RESMGR_NPARTS(1);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, mo_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    rt_motor_msg_t *m;
    uint64_t now;
    if (status != _RESMGR_DEFAULT) return status;
    if (msg->i.dcmd != DCMD_RT_MOTOR_SET) return ENOSYS;
    if (!(ocb->hdr.ioflag & _IO_FLAG_WR)) return EPERM;   /* only the gate opens it for writing */
    if (msg->i.nbytes < sizeof *m) return EINVAL;
    m = _DEVCTL_DATA(msg->i);
    if (I2C >= 0) {
        if (chip_xfer(1, m->speed, m->force)) return EIO;
    } else {
        now = rt_now_ns();
        rt_motor_sim_step(&M, now);
        rt_motor_sim_set(&M, m->speed, m->force, now);
    }
    m->meas_speed = M.speed;
    m->pos_mm = M.pos_mm;
    m->trips = M.trips;
    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = sizeof *m;
    return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof *m);
}

static int on_step(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    if (I2C >= 0) chip_xfer(0, 0, 0);   /* keeps the chip's status fresh */
    else rt_motor_sim_step(&M, rt_now_ns());
    return 0;
}

int main(int argc, char **argv)
{
    static resmgr_connect_funcs_t cfuncs;
    static resmgr_io_funcs_t iofuncs;
    static iofunc_attr_t attr;
    const char *path = "/dev/motor0", *i2c = NULL;
    uint32_t wd = 200;
    int owner_uid = -1, k, coid;
    resmgr_attr_t rattr;
    dispatch_t *dpp;
    dispatch_context_t *ctp;
    struct sigevent ev;
    struct itimerspec its;
    timer_t timer;
    struct sched_param sp = { .sched_priority = 45 };

    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--path") && k + 1 < argc) path = argv[++k];
        else if (!strcmp(argv[k], "--watchdog-ms") && k + 1 < argc) wd = (uint32_t)atoi(argv[++k]);
        else if (!strcmp(argv[k], "--owner-uid") && k + 1 < argc) owner_uid = atoi(argv[++k]);
        else if (!strcmp(argv[k], "--i2c") && k + 1 < argc) i2c = argv[++k];
        else { fprintf(stderr, "usage: ratchet-motor [--path /dev/motor0] [--watchdog-ms N] [--owner-uid UID] [--i2c /dev/i2cN]\n"); return 2; }
    }
    rt_motor_sim_init(&M, wd);
    if (i2c) {
        if ((I2C = open(i2c, O_RDWR)) < 0) { perror(i2c); return 1; }
        if (chip_xfer(0, 0, 0)) { fprintf(stderr, "ratchet-motor: no motor-controller chip at 0x%x on %s\n", RT_I2C_MOTOR_ADDR, i2c); return 1; }
    }

    dpp = dispatch_create_channel(-1, 0);
    if (!dpp) { perror("dispatch_create_channel"); return 1; }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cfuncs, _RESMGR_IO_NFUNCS, &iofuncs);
    iofuncs.read = io_read;
    iofuncs.devctl = io_devctl;
    iofunc_attr_init(&attr, S_IFCHR | 0644, NULL, NULL);
    if (owner_uid >= 0) attr.uid = (uid_t)owner_uid;
    attr.mount = &mountpoint;
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &cfuncs, &iofuncs, &attr) == -1) { perror("resmgr_attach"); return 1; }

    pulse_attach(dpp, 0, PULSE_STEP, on_step, NULL);
    coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    SIGEV_PULSE_INIT(&ev, coid, sp.sched_priority, PULSE_STEP, 0);
    timer_create(CLOCK_MONOTONIC, &ev, &timer);
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = 10000000; /* 100 Hz */
    its.it_interval = its.it_value;
    timer_settime(timer, 0, &its, NULL);
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    if (i2c) fprintf(stderr, "ratchet-motor: drive at %s, motor-controller chip at 0x%x on %s, watchdog %u ms\n", path, RT_I2C_MOTOR_ADDR, i2c, RT_I2C_MOTOR_WD_MS);
    else fprintf(stderr, "ratchet-motor: simulated drive at %s, watchdog %u ms\n", path, wd);
    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
#else
int main(void) { return 0; }
#endif
