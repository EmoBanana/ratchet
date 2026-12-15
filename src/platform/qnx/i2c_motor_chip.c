/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * i2c-ratchet-motor - an I2C bus driver built with QNX's I2C driver
 * framework (libi2c-master), with a simulated motor-controller chip at
 * address 0x40 on its bus (registers in include/ratchet/i2c_motor.h).
 * The framework supplies main() and the /dev/i2cN resource manager
 * (i2c-ratchet-motor -u N); this file supplies the bus functions.
 *
 * ratchet-motor --i2c /dev/i2cN then reaches the motor with the standard
 * I2C devctls, as it would a real motor-controller chip. On a board with
 * a real I2C bus and chip, run the board's I2C driver instead of this one.
 *
 * Built only with qcc for QNX. See docs/QNX_BUILD.md.
 */
#ifdef __QNX__
#include <hw/i2c.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/gate.h"
#include "ratchet/i2c_motor.h"
#include "ratchet/motor.h"

typedef struct {
    rt_motor_sim_t motor;   /* the motor behind the chip, with its watchdog */
    unsigned addr;          /* slave address of the transaction under way */
} chip_t;

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static int chip_version(i2c_libversion_t *v)
{
    v->major = I2CLIB_VERSION_MAJOR;
    v->minor = I2CLIB_VERSION_MINOR;
    v->revision = I2CLIB_REVISION;
    return 0;
}

static void *chip_init(int argc, char *argv[])
{
    chip_t *c = calloc(1, sizeof *c);
    (void)argc; (void)argv;
    if (c) rt_motor_sim_init(&c->motor, RT_I2C_MOTOR_WD_MS);
    return c;
}

static void chip_fini(void *hdl) { free(hdl); }

static int chip_set_slave_addr(void *hdl, unsigned int addr, i2c_addrfmt_t fmt)
{
    ((chip_t *)hdl)->addr = addr;
    return fmt == I2C_ADDRFMT_7BIT ? 0 : -1;
}

static int chip_set_bus_speed(void *hdl, unsigned int speed, unsigned int *ospeed)
{
    (void)hdl;
    if (ospeed) *ospeed = speed;
    return 0;
}

static int chip_driver_info(void *hdl, i2c_driver_info_t *info)
{
    (void)hdl;
    memset(info, 0, sizeof *info);
    info->speed_mode = I2C_SPEED_STANDARD | I2C_SPEED_FAST;
    info->addr_mode = I2C_ADDRFMT_7BIT;
    return 0;
}

/* a write: the register number, then its data */
static i2c_status_t chip_send(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    chip_t *c = hdl;
    const uint8_t *p = buf;
    uint64_t now = rt_now_ns();
    (void)stop;
    if (c->addr != RT_I2C_MOTOR_ADDR) return I2C_STATUS_DONE | I2C_STATUS_NACK | I2C_STATUS_ADDR_NACK;
    rt_motor_sim_step(&c->motor, now);
    if (len >= 5 && p[0] == RT_I2C_MOTOR_COMMAND)
        rt_motor_sim_set(&c->motor, (uint32_t)(p[1] | p[2] << 8), (uint32_t)(p[3] | p[4] << 8), now);
    return I2C_STATUS_DONE;
}

/* a read always returns STATUS */
static i2c_status_t chip_recv(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    chip_t *c = hdl;
    uint8_t st[RT_I2C_MOTOR_STATUS_LEN];
    (void)stop;
    if (c->addr != RT_I2C_MOTOR_ADDR) return I2C_STATUS_DONE | I2C_STATUS_NACK | I2C_STATUS_ADDR_NACK;
    rt_motor_sim_step(&c->motor, rt_now_ns());
    put32(st, (uint32_t)(c->motor.speed * 10 + 0.5));
    put32(st + 4, (uint32_t)c->motor.pos_mm);
    put32(st + 8, (uint32_t)c->motor.trips);
    put32(st + 12, (uint32_t)c->motor.setpoint);
    memset(buf, 0, len);
    memcpy(buf, st, len < sizeof st ? len : sizeof st);
    return I2C_STATUS_DONE;
}

#define ADD(field, fn) \
    do { if (offsetof(i2c_master_funcs_t, field) + sizeof funcs->field <= (size_t)tabsize) funcs->field = fn; } while (0)

int i2c_master_getfuncs(i2c_master_funcs_t *funcs, int tabsize)
{
    ADD(version_info, chip_version);
    ADD(init, chip_init);
    ADD(fini, chip_fini);
    ADD(send, chip_send);
    ADD(recv, chip_recv);
    ADD(set_slave_addr, chip_set_slave_addr);
    ADD(set_bus_speed, chip_set_bus_speed);
    ADD(driver_info, chip_driver_info);
    return 0;
}
#else
int main(void) { return 0; }
#endif
