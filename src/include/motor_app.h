#ifndef MOTOR_APP_H
#define MOTOR_APP_H
/* Motor monitoring: the accelerometer and gyroscope of a running motor are classified Normal or
 * Abnormal on the AKD1500, and "Idle" is reported when the motor is off. The state goes to a
 * connected phone as command 8 ("8:<state>,<confidence in percent>"), and a live vibration
 * picture as binary frames. */

#include <stdbool.h>

#include "motor_features.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The model input: MOTOR_INPUT_H x MOTOR_INPUT_W x 3 channels (see motor_features.h). */
#define MOTOR_APP_INPUT_H MOTOR_INPUT_H
#define MOTOR_APP_INPUT_W MOTOR_INPUT_W

/* The model output, in class order. The "Idle" state is not a class of the model. */
#define MOTOR_APP_CLASS_COUNT 2
#define MOTOR_APP_CLASS_LABELS "Normal;Abnormal;Idle"

/**
 * @brief Start motor monitoring.
 *
 * Stops fall detection and anomaly detection, releases the AKD1500 from keyword spotting,
 * programs the stored motor model unless the AKD1500 already holds it, and starts the 416 Hz
 * IMU capture.
 *
 * @return 0, also when already running; -ENOENT when no motor model is stored; -EIO when it
 *         cannot be programmed or has the wrong shape; or the IMU error.
 */
int motor_app_start(void);

/**
 * @brief Stop motor monitoring and power the IMU down. Starts nothing else.
 *
 * Waits for an inference in progress to finish.
 */
void motor_app_stop(void);

/** @brief Tell whether motor monitoring has been started and not stopped. */
bool motor_app_is_running(void);

/**
 * @brief Install the motor model just stored over BLE.
 *
 * Stops the other use cases, releases the AKD1500 from keyword spotting, programs the model and
 * runs one test inference. Nothing runs afterwards until a use case is started.
 *
 * @return 0, -ENOENT when no motor model is stored, or -EIO when it cannot be programmed, has
 *         the wrong shape or the test inference fails.
 */
int motor_app_install(void);

#ifdef __cplusplus
}
#endif

#endif /* MOTOR_APP_H */
