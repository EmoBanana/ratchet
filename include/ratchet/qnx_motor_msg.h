/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * qnx_motor_msg.h - the devctl() message between ratchetd and the drive's
 * resource manager (/dev/motor0). One devctl() is one MsgSend(): the
 * setpoint goes in and the measured state comes back in the same message.
 */
#ifndef RATCHET_QNX_MOTOR_MSG_H
#define RATCHET_QNX_MOTOR_MSG_H

#include <stdint.h>
#include <devctl.h>

typedef struct rt_motor_msg {
    uint32_t speed;      /* in: setpoint mm/s        */
    uint32_t force;      /* in: force limit N        */
    double   meas_speed; /* out: measured mm/s       */
    double   pos_mm;     /* out: distance travelled  */
    uint64_t trips;      /* out: watchdog stops      */
} rt_motor_msg_t;

#define DCMD_RT_MOTOR_SET __DIOTF(_DCMD_MISC, 0x52, rt_motor_msg_t)

#endif
