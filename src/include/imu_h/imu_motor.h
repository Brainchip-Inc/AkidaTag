#ifndef IMU_MOTOR_H
#define IMU_MOTOR_H

/**
 * @file imu_motor.h
 * @brief IMU capture for motor monitoring: 416 Hz accelerometer windows and a
 *        live vibration preview.
 *
 * The motor model takes 256 accelerometer samples at about 416 Hz together with
 * the gyroscope, which updates at only about 12.5 Hz. The sensor's FIFO delivers
 * both in order, tagged by sensor, so a gyro sample sits at the number of
 * accelerometer samples that came before it. This module reads that FIFO on its
 * own thread, builds each window, and hands it to a callback. It does not use the
 * fall detection stream and does not need CONFIG_IMU_USE_INTERRUPT: the FIFO is
 * polled.
 */

#include <stdbool.h>
#include <stdint.h>

#include "motor_features.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Sensor settings for motor monitoring: accelerometer 416 Hz and +-2 g,
 *  gyroscope 12.5 Hz and +-250 dps, FIFO batching both at those rates. The
 *  gyroscope runs at about one sample per 32 accelerometer samples, as in the
 *  training data. */

/** Called for each complete window, win[axis][sample]: ax, ay, az in g and gx,
 *  gy, gz in dps, the gyro already upsampled to the accelerometer rate. Runs on
 *  the capture thread, so it must return quickly; the window is only valid until
 *  it returns. */
typedef void (*motor_window_cb_t)(float win[MOTOR_AXES][MOTOR_WIN_LEN]);

/** Live vibration preview: MOTOR_VIB_FRAME samples at a time of the real
 *  vibration (milli-g, one channel, high-passed, MOTOR_VIB_RATE_HZ samples a
 *  second). Runs on the capture thread, so it must not block. */
#define MOTOR_VIB_FRAME 32
#define MOTOR_VIB_RATE_HZ 104
typedef void (*motor_vib_cb_t)(const int16_t* mg, uint16_t n);

/** Register the callbacks, before imu_motor_capture_start(). NULL disarms. */
void imu_register_motor_callback(motor_window_cb_t cb);
void imu_register_motor_vib_callback(motor_vib_cb_t cb);

/**
 * @brief Configure the ISM330 for motor monitoring and start the capture thread.
 *
 * Nothing else may use the IMU meanwhile: stop fall detection first.
 *
 * @return 0, also when already running; -ENODEV when the sensor does not answer;
 *         or -EIO.
 */
int imu_motor_capture_start(void);

/** Stop the capture thread, wait for it and power the sensor down. Safe if never
 *  started. */
void imu_motor_capture_stop(void);

bool imu_motor_capture_is_active(void);

struct imu_motor_stats {
    uint32_t fifo_overflows;
    uint32_t read_errors;
    uint32_t windows;         /* windows delivered */
    uint32_t windows_skipped; /* no usable gyro knots, or the ring was overrun */
    uint32_t stream_resets;   /* gaps in the sample stream */
};
void imu_motor_get_stats(struct imu_motor_stats* st);

#ifdef __cplusplus
}
#endif

#endif /* IMU_MOTOR_H */
