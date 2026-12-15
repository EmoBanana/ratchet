/*
 * Ratchet - tighten-only safety rules for machines on QNX.
 * SPDX-License-Identifier: MIT
 *
 * i2c_motor.h - register map of the motor-controller chip that
 * i2c-ratchet-motor simulates on its I2C bus, and that ratchet-motor
 * --i2c drives. All values are little-endian.
 *   COMMAND (write 5 bytes: reg, speed mm/s u16, force N u16): new
 *           setpoint; resets the chip's command watchdog
 *   STATUS  (read 16 bytes after any write): speed in 0.1 mm/s u32,
 *           distance mm u32, watchdog stops u32, setpoint mm/s u32
 * The chip brakes the motor to a stop by itself when no command comes for
 * RT_I2C_MOTOR_WD_MS.
 */
#ifndef RATCHET_I2C_MOTOR_H
#define RATCHET_I2C_MOTOR_H

#define RT_I2C_MOTOR_ADDR        0x40
#define RT_I2C_MOTOR_COMMAND     0x00
#define RT_I2C_MOTOR_STATUS      0x10
#define RT_I2C_MOTOR_STATUS_LEN  16
#define RT_I2C_MOTOR_WD_MS       200

#endif
