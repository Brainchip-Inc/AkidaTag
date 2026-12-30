#ifndef MOTOR_FEATURES_H
#define MOTOR_FEATURES_H

/**
 * @file motor_features.h
 * @brief Pre-processing for the motor monitoring (Normal / Abnormal) model.
 *
 * Turns one window of IMU data into the uint8 [66, 7, 3] tensor the Akida 1.0
 * model takes, in the same way the model was trained:
 *
 *   1. gyro upsampling   the gyroscope updates at ~12.5 Hz while the
 *                        accelerometer runs at ~416 Hz; the gyro is brought to
 *                        the accelerometer rate with a not-a-knot cubic spline
 *                        (scipy CubicSpline(..., bc_type="not-a-knot")).
 *   2. window            256 samples (~0.62 s at 416 Hz).
 *   3. DC removal        the mean of each axis of the window is subtracted
 *                        (static bias and gravity).
 *   4. idle gate         AC accelerometer RMS below 0.03 g means the motor is
 *                        off / idle and the model is not run.
 *   5. STFT              per axis, 64-sample Hann segments, step 32, 33 bins
 *                        x 7 frames, magnitude scaled by 1/sum(window), then
 *                        log1p (scipy.signal.stft defaults, boundary=None,
 *                        padded=False).
 *   6. quantisation      value / SCALE[axis] clipped to [0, 1] and scaled to
 *                        uint8, with the fixed training-set 99.9th percentile
 *                        SCALE per axis.
 *   7. layout            accelerometer STFT (33, 7, 3) stacked on top of the
 *                        gyroscope STFT (33, 7, 3) -> (66, 7, 3), row-major
 *                        [height][width][channel] = [freq][time][axis].
 *
 * The code is plain C with no Zephyr dependency, so it can be checked on a
 * host against the Python reference.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Axes per window, in order ax, ay, az, gx, gy, gz. */
#define MOTOR_AXES 6
/** Samples per window. */
#define MOTOR_WIN_LEN 256
/** STFT segment length, step, bins and frames per window. */
#define MOTOR_STFT_NPERSEG 64
#define MOTOR_STFT_STEP 32
#define MOTOR_STFT_BINS 33
#define MOTOR_STFT_FRAMES 7
/** Akida input tensor: height (accel 33 + gyro 33), width (frames), channels. */
#define MOTOR_INPUT_H 66
#define MOTOR_INPUT_W 7
#define MOTOR_INPUT_C 3
#define MOTOR_INPUT_BYTES (MOTOR_INPUT_H * MOTOR_INPUT_W * MOTOR_INPUT_C)
/** Largest number of gyro knots motor_gyro_upsample() accepts. */
#define MOTOR_MAX_KNOTS 32
/** AC accelerometer RMS (g) below which a window is idle / off. */
#define MOTOR_IDLE_RMS_G_DEFAULT 0.03f

/** Fixed training-set 99.9th percentile of log1p(|STFT|) per axis
 *  (ax, ay, az, gx, gy, gz). Never recomputed on live data. */
extern const float motor_scales[MOTOR_AXES];

typedef enum {
    MOTOR_FEAT_OK = 0,   /**< tensor written, run the model */
    MOTOR_FEAT_IDLE = 1, /**< AC RMS below the gate, tensor not written */
} motor_feat_status_t;

/**
 * @brief Upsample the three gyro axes onto the accelerometer sample grid.
 *
 * Fits a not-a-knot cubic spline through the gyro updates and evaluates it at
 * positions 0, 1, ..., len-1.
 *
 * @param kx   Knot positions in accelerometer samples, relative to the first
 *             output sample, strictly increasing. Must bracket 0..len-1.
 * @param ky   Gyro value at each knot, [knot][gx, gy, gz].
 * @param n    Number of knots, 4..MOTOR_MAX_KNOTS.
 * @param len  Number of output samples, at most MOTOR_WIN_LEN.
 * @param out  out[axis][i] = spline value at position i.
 * @return 0 on success, -1 if the knots are unusable.
 */
int motor_gyro_upsample(const float* kx, const float (*ky)[3], int n, int len,
                        float (*out)[MOTOR_WIN_LEN]);

/**
 * @brief log1p(|STFT|) of one 256-sample axis: 33 bins x 7 frames.
 */
void motor_stft_logmag(const float x[MOTOR_WIN_LEN], float out[MOTOR_STFT_BINS][MOTOR_STFT_FRAMES]);

/**
 * @brief Build the model input from one window.
 *
 * @param win        win[axis][sample] in g (accelerometer) and dps (gyro).
 *                   DC is removed from it in place.
 * @param idle_rms_g Idle gate threshold in g.
 * @param out        Receives the [66][7][3] tensor when MOTOR_FEAT_OK.
 * @param ac_rms_g   Receives the AC accelerometer RMS (g); may be NULL.
 */
motor_feat_status_t motor_features_build(float win[MOTOR_AXES][MOTOR_WIN_LEN], float idle_rms_g,
                                         uint8_t out[MOTOR_INPUT_H][MOTOR_INPUT_W][MOTOR_INPUT_C],
                                         float* ac_rms_g);

#ifdef __cplusplus
}
#endif

#endif /* MOTOR_FEATURES_H */
