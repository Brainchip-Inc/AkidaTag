#include <errno.h>
#include <math.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>

#include "akida.h"
#include "infer_utils.h"

extern "C" {
#include "ble_services/ble_initialization.h"
#include "error.h"
#include "fall_app.h"
#include "gpio/gpio.h"
#include "imu_h/imu.h"
#include "kws_app.h"
#include "led_init.h"
#include "model_slot.h"
}

LOG_MODULE_REGISTER(fall_app, LOG_LEVEL_INF);

/* A window is classified every FALL_STRIDE samples, every 0.5 s. */
#define FALL_STRIDE 100
#define FALL_CLASS_FALL 1
/* As in keyword spotting: a fall is reported when an exponential moving average
 * of the fall probability reaches the threshold, and the average then restarts. */
#define FALL_SMOOTHING_ALPHA 0.7f
#define FALL_THRESHOLD 0.5f
/* One fall shows in two or three overlapping windows; report it once. */
#define FALL_HOLD_OFF_MS 2000

/* The IMU settings the model was trained with: 208 Hz, +-8 g, +-1000 dps. */
#define FALL_IMU_ODR ISM_XL_ODR_208HZ
#define FALL_IMU_ACC_FS ISM_XL_FS_8G
#define FALL_IMU_GYRO_FS ISM_G_FS_1000DPS

#define FALL_QUEUE_STACK_SIZE 4096
#define FALL_QUEUE_PRIORITY 7

/* The feature normalization the model was trained with, in the feature order
 * ax, ay, az, |a|, gx, gy, gz, |g|, with acceleration in g and angular rate in
 * dps. */
static const float feature_mean[FALL_APP_FEATURES] = {
    -0.3150162398815155f, 0.32129576802253723f, -0.371142715215683f, 2.5211660861968994f,
    68.25862121582031f,   55.33150863647461f,   3.8555378913879395f, 253.74557495117188f,
};
static const float feature_std[FALL_APP_FEATURES] = {
    7.83920955657959f,   5.581924915313721f, 5.294520854949951f, 10.692571640014648f,
    1641.2286376953125f, 513.5389404296875f, 646.242431640625f,  1817.2191162109375f,
};
/* z-scores are clipped to +-FALL_Z_CLIP, and the model's input rescaling maps
 * 0..255 back onto that range. */
#define FALL_Z_CLIP 4.0f
#define FALL_QUANT_STEP (2.0f * FALL_Z_CLIP / 255.0f)

static const uint32_t input_dims[] = {FALL_APP_WINDOW_LEN, FALL_APP_FEATURES, 1};

/* Quantized features of the latest samples, a ring whose oldest row is
 * window[window_next]. Touched only on the IMU thread while capturing. */
static uint8_t window[FALL_APP_WINDOW_LEN][FALL_APP_FEATURES];
static uint32_t window_next;
static uint32_t samples_seen;

/* The window being classified; the work queue owns it while inference_busy is
 * set. */
static uint8_t __aligned(4) input[FALL_APP_WINDOW_LEN][FALL_APP_FEATURES];
static atomic_t inference_busy;

/* running, capturing and model_ready change under state_lock. */
static K_MUTEX_DEFINE(state_lock);
static volatile bool running;
static bool capturing;
static volatile bool model_ready;

static int64_t last_event_ms = -FALL_HOLD_OFF_MS;
static uint32_t windows_classified;
static uint32_t windows_dropped;
static uint32_t falls_detected;
static float last_probability;
static float smoothed_probability;

K_THREAD_STACK_DEFINE(fall_queue_stack, FALL_QUEUE_STACK_SIZE);
static struct k_work_q fall_queue;

static void inference_handler(struct k_work* work);
static void calibration_handler(struct k_work* work);
static K_WORK_DEFINE(inference_work, inference_handler);
static K_WORK_DEFINE(calibration_work, calibration_handler);

/**
 * @brief Map one feature onto the model's 0..255 input scale.
 *
 * @param value    Feature value in g or dps.
 * @param feature  Index of the feature, for its normalization.
 * @return The quantized feature.
 */
static uint8_t quantize(float value, int feature) {
    float z = (value - feature_mean[feature]) / feature_std[feature];
    z = fminf(fmaxf(z, -FALL_Z_CLIP), FALL_Z_CLIP);
    return (uint8_t)roundf((z + FALL_Z_CLIP) / FALL_QUANT_STEP);
}

/**
 * @brief Hand the window, oldest sample first, to the work queue to classify.
 *
 * Drops the window when the previous one is still being classified.
 */
static void submit_window(void) {
    if (!atomic_cas(&inference_busy, 0, 1)) {
        windows_dropped++;
        return;
    }
    size_t older = FALL_APP_WINDOW_LEN - window_next;
    memcpy(input[0], window[window_next], older * sizeof(window[0]));
    memcpy(input[older], window[0], window_next * sizeof(window[0]));
    k_work_submit_to_queue(&fall_queue, &inference_work);
}

/**
 * @brief Add one IMU sample to the window, and classify a full window every
 *        FALL_STRIDE samples.
 *
 * @param sample  Calibrated sample, on the IMU thread.
 */
static void on_imu_sample(const struct imu_sample* sample) {
    const float* acc = sample->acc;
    const float* gyro = sample->gyro;
    const float features[FALL_APP_FEATURES] = {
        acc[0],  acc[1],  acc[2],  sqrtf(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]),
        gyro[0], gyro[1], gyro[2], sqrtf(gyro[0] * gyro[0] + gyro[1] * gyro[1] + gyro[2] * gyro[2]),
    };

    for (int i = 0; i < FALL_APP_FEATURES; i++) {
        window[window_next][i] = quantize(features[i], i);
    }
    window_next = (window_next + 1) % FALL_APP_WINDOW_LEN;
    samples_seen++;
    if (samples_seen >= FALL_APP_WINDOW_LEN &&
        (samples_seen - FALL_APP_WINDOW_LEN) % FALL_STRIDE == 0) {
        submit_window();
    }
}

/**
 * @brief Start the IMU stream into an empty window, and show fall detection as
 *        running inference on the LED. Caller holds state_lock.
 *
 * @return 0, or the IMU error.
 */
static int start_capture(void) {
    int rc = imu_configure(FALL_IMU_ODR, FALL_IMU_ACC_FS, FALL_IMU_GYRO_FS);
    if (rc == 0) {
        window_next = 0;
        samples_seen = 0;
        rc = imu_stream_start(on_imu_sample);
    }
    capturing = (rc == 0);
    led_set_inference(LED_INFERENCE_FALL, capturing);
    smoothed_probability = 0.0f;
    return rc;
}

/**
 * @brief Stop the IMU stream, if it runs, power the IMU down, and clear fall
 *        detection's running inference on the LED. Caller holds state_lock.
 */
static void stop_capture(void) {
    if (capturing) {
        imu_stream_stop();
        capturing = false;
        led_set_inference(LED_INFERENCE_FALL, false);
    }
}

/**
 * @brief Program the stored fall model and check it has the shape this use
 *        case feeds it.
 *
 * @return 0, -ENOENT when no fall model is stored, or -EIO.
 */
static int program_fall_model(void) {
    model_meta_t meta;
    model_data_meta_t data_meta;
    uint8_t can_learn = 0;

    model_ready = false;
    int rc = model_slot_program(MODEL_SLOT_FALL, &meta, &data_meta, &can_learn);
    if (rc != 0) {
        return rc;
    }
    uint32_t outputs = meta.output_shape[0] * meta.output_shape[1] * meta.output_shape[2];
    if (meta.input_shape[0] != FALL_APP_WINDOW_LEN || meta.input_shape[1] != FALL_APP_FEATURES ||
        meta.input_shape[2] != 1 || outputs != FALL_APP_CLASS_COUNT || can_learn) {
        LOG_ERR("fall model takes %ux%ux%u with %u outputs; fall detection needs %ux%ux1 with %u",
                meta.input_shape[0], meta.input_shape[1], meta.input_shape[2], outputs,
                FALL_APP_WINDOW_LEN, FALL_APP_FEATURES, FALL_APP_CLASS_COUNT);
        return -EIO;
    }
    model_ready = true;
    return 0;
}

/**
 * @brief Classify one window on the AKD1500.
 *
 * @param window_input  Quantized window, oldest sample first.
 * @param scores        Receives the score of each class.
 * @return 0, -ENODEV when the AKD1500 no longer holds the fall model, or -EIO.
 */
static int classify(const uint8_t* window_input, float scores[FALL_APP_CLASS_COUNT]) {
    int rc = -ENODEV;

    model_slot_lock();
    if (model_slot_loaded() == MODEL_SLOT_FALL && model_ready) {
        akd_wake_get();
        rc = akida_predict((uint8_t*)window_input, (uint32_t*)input_dims, scores,
                           FALL_APP_CLASS_COUNT * sizeof(float)) == SUCCESS
                 ? 0
                 : -EIO;
        akd_wake_put();
    }
    model_slot_unlock();
    return rc;
}

/**
 * @brief Report a detected fall to a connected phone and on the LED.
 *
 * @param probability  Smoothed probability of the fall class, 0..1.
 */
static void report_fall(float probability) {
    falls_detected++;
    last_event_ms = k_uptime_get();
    LOG_INF("Fall detected (%.1f%%)", (double)(probability * 100.0f));
    if (is_ble_connected() && event_flag) {
        send_event(CMD_DEPLOY_START, "fall", probability * 100.0f);
    }
#ifdef CONFIG_AKIDATAG_BOARD
    led_set_state(LED_STATE_DETECTED);
    k_sem_give(&led_sem);
#endif
}

/**
 * @brief Classify the submitted window and report a fall.
 */
static void inference_handler(struct k_work* work) {
    ARG_UNUSED(work);
    float scores[FALL_APP_CLASS_COUNT];

    int rc = classify(&input[0][0], scores);
    atomic_clear(&inference_busy);
    if (rc == -ENODEV) {
        LOG_WRN("The AKD1500 no longer holds the fall model, fall detection stopped");
        k_mutex_lock(&state_lock, K_FOREVER);
        running = false;
        stop_capture();
        k_mutex_unlock(&state_lock);
        return;
    }
    if (rc != 0) {
        LOG_ERR("fall inference failed");
        return;
    }

    softmax(scores, FALL_APP_CLASS_COUNT);
    last_probability = scores[FALL_CLASS_FALL];
    smoothed_probability = FALL_SMOOTHING_ALPHA * last_probability +
                           (1.0f - FALL_SMOOTHING_ALPHA) * smoothed_probability;
    windows_classified++;
    if (running && smoothed_probability >= FALL_THRESHOLD &&
        k_uptime_get() - last_event_ms >= FALL_HOLD_OFF_MS) {
        report_fall(smoothed_probability);
        smoothed_probability = 0.0f;
    }
}

/**
 * @brief Calibrate the IMU, resume detection, and tell a connected phone.
 */
static void calibration_handler(struct k_work* work) {
    ARG_UNUSED(work);

    k_mutex_lock(&state_lock, K_FOREVER);
    stop_capture();
    k_mutex_unlock(&state_lock);

    LOG_INF("Calibrating the IMU, keep the tag still, flat and top side up");
    int rc = imu_configure(FALL_IMU_ODR, FALL_IMU_ACC_FS, FALL_IMU_GYRO_FS);
    if (rc == 0) {
        rc = imu_calibrate();
    }
    LOG_INF("IMU calibration %s (%d)", rc == 0 ? "done" : "failed", rc);

    k_mutex_lock(&state_lock, K_FOREVER);
    /* A start during the calibration may have begun capturing. */
    stop_capture();
    if (rc == 0 && running) {
        start_capture();
    } else {
        imu_stream_stop();
    }
    k_mutex_unlock(&state_lock);

    if (is_ble_connected()) {
        send_imu_calibration(imu_is_calibrated());
    }
}

extern "C" void fall_app_init(void) {
    const struct k_work_queue_config config = {.name = "fall_app"};

    k_work_queue_start(&fall_queue, fall_queue_stack, K_THREAD_STACK_SIZEOF(fall_queue_stack),
                       FALL_QUEUE_PRIORITY, &config);
}

extern "C" int fall_app_start(void) {
    int rc = 0;

    k_mutex_lock(&state_lock, K_FOREVER);
    if (!running) {
        bool loaded = model_slot_loaded() == MODEL_SLOT_FALL && model_ready;
        model_meta_t stored;

        if (!loaded && !file_transfer_slot_has_model(MODEL_SLOT_FALL, &stored)) {
            rc = -ENOENT;
        } else {
            kws_app_release();
            if (!loaded) {
                rc = program_fall_model();
            }
            if (rc == 0 && imu_is_calibrated()) {
                rc = start_capture();
            }
            running = (rc == 0);
        }
    }
    k_mutex_unlock(&state_lock);
    LOG_INF("fall detection %s (%d)", rc == 0 ? "running" : "not started", rc);
    return rc;
}

extern "C" void fall_app_stop(void) {
    struct k_work_sync sync;

    k_mutex_lock(&state_lock, K_FOREVER);
    if (running || capturing) {
        LOG_INF("fall detection stopped");
    }
    running = false;
    stop_capture();
    k_mutex_unlock(&state_lock);
    k_work_flush(&inference_work, &sync);
}

extern "C" bool fall_app_is_running(void) {
    return running;
}

extern "C" void fall_app_calibrate(void) {
    k_work_submit_to_queue(&fall_queue, &calibration_work);
}

extern "C" bool fall_app_is_calibrated(void) {
    return imu_is_calibrated();
}

extern "C" int fall_app_install(void) {
    float scores[FALL_APP_CLASS_COUNT];

    fall_app_stop();
    kws_app_release();

    k_mutex_lock(&state_lock, K_FOREVER);
    int rc = program_fall_model();
    if (rc == 0 && !atomic_cas(&inference_busy, 0, 1)) {
        rc = -EBUSY;
    } else if (rc == 0) {
        /* Every feature at its mean. */
        memset(input, (int)roundf(FALL_Z_CLIP / FALL_QUANT_STEP), sizeof(input));
        rc = classify(&input[0][0], scores);
        atomic_clear(&inference_busy);
    }
    k_mutex_unlock(&state_lock);

    if (rc == 0) {
        softmax(scores, FALL_APP_CLASS_COUNT);
        LOG_INF("fall model installed, test window scores no_fall %.2f fall %.2f",
                (double)scores[0], (double)scores[FALL_CLASS_FALL]);
    }
    return rc;
}

/**
 * @brief Shell: start fall detection.
 */
static int cmd_fall_start(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    int rc = fall_app_start();
    if (rc != 0) {
        shell_error(sh, "fall detection not started (%d)", rc);
    } else if (!imu_is_calibrated()) {
        shell_print(sh, "fall detection waits for calibration: fall calibrate");
    }
    return rc;
}

/**
 * @brief Shell: stop fall detection.
 */
static int cmd_fall_stop(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(sh);
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    fall_app_stop();
    return 0;
}

/**
 * @brief Shell: calibrate the IMU in the background.
 */
static int cmd_fall_calibrate(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    fall_app_calibrate();
    shell_print(sh, "calibrating for about 2.5 s, keep the tag still, flat and top side up");
    return 0;
}

/**
 * @brief Shell: print the fall detection state and counters.
 */
static int cmd_fall_show(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "running %d, capturing %d, calibrated %d, model ready %d", running, capturing,
                imu_is_calibrated(), model_ready && model_slot_loaded() == MODEL_SLOT_FALL);
    shell_print(sh, "windows classified %u, dropped %u, falls %u, last fall probability %.2f",
                windows_classified, windows_dropped, falls_detected, (double)last_probability);
    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    fall_cmds, SHELL_CMD(start, NULL, "Start fall detection", cmd_fall_start),
    SHELL_CMD(stop, NULL, "Stop fall detection", cmd_fall_stop),
    SHELL_CMD(calibrate, NULL, "Calibrate the IMU", cmd_fall_calibrate),
    SHELL_CMD(show, NULL, "Show the fall detection state", cmd_fall_show), SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(fall, &fall_cmds, "Fall detection", NULL);
