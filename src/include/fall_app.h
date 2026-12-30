#ifndef FALL_APP_H
#define FALL_APP_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The model input: FALL_APP_WINDOW_LEN samples 5 ms apart, FALL_APP_FEATURES
 * features each. */
#define FALL_APP_WINDOW_LEN 200
#define FALL_APP_FEATURES 8

/* The model output, in class order. */
#define FALL_APP_CLASS_COUNT 2
#define FALL_APP_CLASS_LABELS "no_fall;fall"

/**
 * @brief Start fall detection.
 *
 * Releases the AKD1500 from keyword spotting, programs the stored fall model
 * unless the AKD1500 already holds it, and starts the IMU once it is
 * calibrated: detection runs only while the IMU is calibrated. Keyword spotting
 * is left untouched when no fall model is stored.
 *
 * @return 0, also when already running; -ENOENT when no fall model is stored;
 *         -EIO when it cannot be programmed or has the wrong shape; or the IMU
 *         error.
 */
int fall_app_start(void);

/**
 * @brief Start fall detection as fall_app_start() does, without ending a voice check that is open.
 *
 * For the voice check itself, which swaps back to fall detection when it is done. See
 * fall_alert.h.
 */
int fall_app_resume(void);

/**
 * @brief Stop fall detection as fall_app_stop() does, without ending a voice check that is open.
 */
void fall_app_pause(void);

/**
 * @brief Stop fall detection and power the IMU down. Starts nothing else.
 *
 * Also ends a voice check that is open, see fall_alert.h.
 *
 * Waits for an inference in progress to finish.
 */
void fall_app_stop(void);

/**
 * @brief Tell whether fall detection has been started and not stopped.
 */
bool fall_app_is_running(void);

/**
 * @brief Calibrate the IMU in the background, about 2.5 s.
 *
 * Detection pauses during the calibration and resumes after a successful one.
 * When it ends, the result is sent to a connected phone as CMD_IMU_CALIBRATE.
 */
void fall_app_calibrate(void);

/**
 * @brief Tell whether the IMU is calibrated, which detection needs.
 */
bool fall_app_is_calibrated(void);

/**
 * @brief Install the fall model just stored over BLE.
 *
 * Stops fall detection, releases the AKD1500 from keyword spotting, programs
 * the model and runs one test inference. Nothing runs afterwards until a use
 * case is started.
 *
 * @return 0, -ENOENT when no fall model is stored, -EIO when it cannot be
 *         programmed, has the wrong shape or the test inference fails, or
 *         -EBUSY when a window captured as detection stopped is still being
 *         classified.
 */
int fall_app_install(void);

#ifdef __cplusplus
}
#endif

#endif /* FALL_APP_H */
