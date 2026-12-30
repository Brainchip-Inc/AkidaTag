/* Motor monitoring. The IMU capture thread (imu_motor.c) builds 256-sample windows; each one is
 * turned into the model's [66, 7, 3] input there, classified on the shared inference thread, and
 * the confirmed state is sent to a connected phone as command 8. */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>

#include "akida.h"
#include "infer_utils.h"

extern "C" {
#include "anomaly_app.h"
#include "ble_services/ble_initialization.h"
#include "error.h"
#include "fall_app.h"
#include "gpio/gpio.h"
#include "imu_h/imu_motor.h"
#include "kws_app.h"
#include "led_init.h"
#include "model_slot.h"
#include "motor_app.h"
}

LOG_MODULE_REGISTER(motor_app, LOG_LEVEL_INF);

#define MOTOR_LABEL_IDLE "Idle"
/* Windows (each ~0.62 s) in a row that must agree before the reported state changes. */
#define MOTOR_CONFIRM_DEFAULT 2
/* A confirmed, unchanged state is repeated this often so the phone can tell the board is still
 * monitoring. */
#define MOTOR_HEARTBEAT_MS 5000

#define MOTOR_STATE_NONE (-2)
#define MOTOR_STATE_IDLE (-1)

static const char* const motor_tags[MOTOR_APP_CLASS_COUNT] = {"Normal", "Abnormal"};
static const uint32_t input_dims[] = {MOTOR_INPUT_H, MOTOR_INPUT_W, MOTOR_INPUT_C};

/* The window being classified; the work queue owns it while inference_busy is set. */
static uint8_t __aligned(32) input[MOTOR_INPUT_H][MOTOR_INPUT_W][MOTOR_INPUT_C];
static bool input_is_idle;
static float input_rms_g;
static atomic_t inference_busy;

/* running, capturing and model_ready change under state_lock. */
static K_MUTEX_DEFINE(state_lock);
static volatile bool running;
static bool capturing;
static volatile bool model_ready;

static float idle_rms_g = MOTOR_IDLE_RMS_G_DEFAULT;
static int confirm_threshold = MOTOR_CONFIRM_DEFAULT;

/* Touched only on the inference thread (and reset while no capture runs). */
static int state = MOTOR_STATE_NONE;
static int pending_state = MOTOR_STATE_NONE;
static int pending_count;
static int64_t last_report_ms;

static uint32_t windows_classified;
static uint32_t windows_dropped;
static uint32_t windows_idle;
static float last_confidence;

static void inference_handler(struct k_work* work);
static K_WORK_DEFINE(inference_work, inference_handler);

/**
 * @brief Count one window's state and report it when it changes.
 *
 * A new state has to be seen for confirm_threshold windows in a row before it is reported, so a
 * single odd window does not flip the state. A state that stays the same is repeated every
 * MOTOR_HEARTBEAT_MS.
 *
 * @param window_state  MOTOR_STATE_IDLE or a class index of the model.
 * @param confidence    Confidence in percent, 100 for idle.
 */
static void report_window(int window_state, float confidence) {
    if (window_state != pending_state) {
        pending_state = window_state;
        pending_count = 1;
    } else if (pending_count < 1000) {
        pending_count++;
    }
    if (pending_count < confirm_threshold) {
        return;
    }

    int64_t now = k_uptime_get();
    bool changed = window_state != state;
    bool heartbeat = !changed && now - last_report_ms >= MOTOR_HEARTBEAT_MS;
    if (!changed && !heartbeat) {
        return;
    }
    state = window_state;
    last_report_ms = now;

    const char* label = window_state == MOTOR_STATE_IDLE ? MOTOR_LABEL_IDLE : motor_tags[window_state];
    if (changed) {
        LOG_INF("Motor: %s (%.1f%%, ac rms %.3f g)", label, (double)confidence, (double)input_rms_g);
    }
    /* The phone shows command 8 events as the use case's result. */
    if (is_ble_connected() && event_flag) {
        send_event(CMD_DEPLOY_START, label, confidence);
    }
}

/**
 * @brief Turn one IMU window into the model input and queue it, on the IMU capture thread.
 *
 * Drops the window when the previous one is still being classified.
 *
 * @param win  win[axis][sample], ax ay az in g and gx gy gz in dps.
 */
static void on_motor_window(float win[MOTOR_AXES][MOTOR_WIN_LEN]) {
    if (!atomic_cas(&inference_busy, 0, 1)) {
        windows_dropped++;
        return;
    }
    float rms = 0.0f;
    motor_feat_status_t status = motor_features_build(win, idle_rms_g, input, &rms);
    input_rms_g = rms;
    input_is_idle = status == MOTOR_FEAT_IDLE;
    model_slot_submit(&inference_work);
}

/**
 * @brief Start the IMU capture and show motor monitoring as running inference on the LED.
 *        Caller holds state_lock.
 *
 * @return 0, or the IMU error.
 */
static int start_capture(void) {
    state = MOTOR_STATE_NONE;
    pending_state = MOTOR_STATE_NONE;
    pending_count = 0;
    last_report_ms = 0;

    imu_register_motor_callback(on_motor_window);
    imu_register_motor_vib_callback(send_vib_wave);
    int rc = imu_motor_capture_start();
    if (rc != 0) {
        imu_register_motor_callback(NULL);
        imu_register_motor_vib_callback(NULL);
    }
    capturing = (rc == 0);
    led_set_inference(LED_INFERENCE_MOTOR, capturing);
    return rc;
}

/**
 * @brief Stop the IMU capture, if it runs, and power the IMU down. Caller holds state_lock.
 */
static void stop_capture(void) {
    if (capturing) {
        imu_motor_capture_stop();
        imu_register_motor_callback(NULL);
        imu_register_motor_vib_callback(NULL);
        capturing = false;
        led_set_inference(LED_INFERENCE_MOTOR, false);
    }
}

/**
 * @brief Program the stored motor model and check it has the shape this use case feeds it.
 *
 * model_slot_program_fixed_shape() cannot be used: it requires one input channel and the motor
 * model has three.
 *
 * @return 0, -ENOENT when no motor model is stored, or -EIO.
 */
static int program_motor_model(void) {
    model_meta_t meta;
    model_data_meta_t data_meta;
    uint8_t can_learn = 0;

    model_ready = false;
    int rc = model_slot_program(MODEL_SLOT_MOTOR, &meta, &data_meta, &can_learn);
    if (rc != 0) {
        return rc;
    }
    const uint32_t outputs = meta.output_shape[0] * meta.output_shape[1] * meta.output_shape[2];
    if (meta.input_shape[0] != MOTOR_INPUT_H || meta.input_shape[1] != MOTOR_INPUT_W ||
        meta.input_shape[2] != MOTOR_INPUT_C || outputs != MOTOR_APP_CLASS_COUNT || can_learn) {
        LOG_ERR("motor model takes %ux%ux%u with %u outputs; this use case needs %dx%dx%d with %d",
                meta.input_shape[0], meta.input_shape[1], meta.input_shape[2], outputs,
                MOTOR_INPUT_H, MOTOR_INPUT_W, MOTOR_INPUT_C, MOTOR_APP_CLASS_COUNT);
        return -EIO;
    }
    model_ready = true;
    return 0;
}

/**
 * @brief Classify the input on the AKD1500.
 *
 * @param scores  Receives the score of each class.
 * @return 0, -ENODEV when the AKD1500 no longer holds the motor model, or -EIO.
 */
static int classify(float scores[MOTOR_APP_CLASS_COUNT]) {
    int rc = -ENODEV;

    model_slot_lock();
    if (model_slot_loaded() == MODEL_SLOT_MOTOR && model_ready) {
        akd_wake_get();
        rc = akida_predict(&input[0][0][0], (uint32_t*)input_dims, scores,
                           MOTOR_APP_CLASS_COUNT * sizeof(float)) == SUCCESS
                 ? 0
                 : -EIO;
        akd_wake_put();
    }
    model_slot_unlock();
    return rc;
}

/**
 * @brief Classify the submitted window, or report it idle, on the inference thread.
 */
static void inference_handler(struct k_work* work) {
    ARG_UNUSED(work);
    float scores[MOTOR_APP_CLASS_COUNT];

    if (input_is_idle) {
        windows_idle++;
        atomic_clear(&inference_busy);
        if (running) {
            report_window(MOTOR_STATE_IDLE, 100.0f);
        }
        return;
    }

    int rc = classify(scores);
    atomic_clear(&inference_busy);
    if (rc == -ENODEV) {
        LOG_WRN("The AKD1500 no longer holds the motor model, motor monitoring stopped");
        k_mutex_lock(&state_lock, K_FOREVER);
        running = false;
        stop_capture();
        k_mutex_unlock(&state_lock);
        return;
    }
    if (rc != 0) {
        LOG_ERR("motor inference failed");
        return;
    }

    softmax(scores, MOTOR_APP_CLASS_COUNT);
    int best = scores[1] > scores[0] ? 1 : 0;
    last_confidence = scores[best] * 100.0f;
    windows_classified++;
    if (running) {
        report_window(best, last_confidence);
    }
}

extern "C" int motor_app_start(void) {
    int rc = 0;

    if (running) {
        return 0;
    }
    /* Only one use case owns the AKD1500 and the IMU. Stopped before taking state_lock, as
     * their own stops wait on work that must not wait on ours. */
    fall_app_stop();
    anomaly_app_stop();

    k_mutex_lock(&state_lock, K_FOREVER);
    if (!running) {
        bool loaded = model_slot_loaded() == MODEL_SLOT_MOTOR && model_ready;
        model_meta_t stored;

        if (!loaded && !file_transfer_slot_has_model(MODEL_SLOT_MOTOR, &stored)) {
            rc = -ENOENT;
        } else {
            kws_app_release();
            if (!loaded) {
                rc = program_motor_model();
            }
            if (rc == 0) {
                rc = start_capture();
            }
            running = (rc == 0);
        }
    }
    k_mutex_unlock(&state_lock);
    LOG_INF("motor monitoring %s (%d)", rc == 0 ? "running" : "not started", rc);
    return rc;
}

extern "C" void motor_app_stop(void) {
    struct k_work_sync sync;

    k_mutex_lock(&state_lock, K_FOREVER);
    if (running || capturing) {
        LOG_INF("motor monitoring stopped");
    }
    running = false;
    stop_capture();
    k_mutex_unlock(&state_lock);
    k_work_flush(&inference_work, &sync);
}

extern "C" bool motor_app_is_running(void) {
    return running;
}

extern "C" int motor_app_install(void) {
    float scores[MOTOR_APP_CLASS_COUNT];

    motor_app_stop();
    fall_app_stop();
    anomaly_app_stop();
    kws_app_release();

    k_mutex_lock(&state_lock, K_FOREVER);
    int rc = program_motor_model();
    if (rc == 0 && !atomic_cas(&inference_busy, 0, 1)) {
        rc = -EBUSY;
    } else if (rc == 0) {
        /* A mid-grey window. */
        memset(input, 128, sizeof(input));
        rc = classify(scores);
        atomic_clear(&inference_busy);
    }
    k_mutex_unlock(&state_lock);

    if (rc == 0) {
        softmax(scores, MOTOR_APP_CLASS_COUNT);
        LOG_INF("motor model installed, test window scores %s %.2f %s %.2f", motor_tags[0],
                (double)scores[0], motor_tags[1], (double)scores[1]);
    }
    return rc;
}

/* ---- shell ---- */

static int cmd_motor_start(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    int rc = motor_app_start();
    if (rc != 0) {
        shell_error(sh, "motor monitoring not started (%d)", rc);
    }
    return rc;
}

static int cmd_motor_stop(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(sh);
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    motor_app_stop();
    return 0;
}

static int cmd_motor_idle(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    float v = strtof(argv[1], NULL);
    idle_rms_g = v < 0.0f ? 0.0f : v;
    shell_print(sh, "idle gate %.3f g", (double)idle_rms_g);
    return 0;
}

static int cmd_motor_confirm(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    int n = atoi(argv[1]);
    confirm_threshold = n < 1 ? 1 : n;
    shell_print(sh, "confirm windows %d", confirm_threshold);
    return 0;
}

static int cmd_motor_show(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    struct imu_motor_stats st;

    imu_motor_get_stats(&st);
    shell_print(sh, "running %d, capturing %d, model ready %d", running, capturing,
                model_ready && model_slot_loaded() == MODEL_SLOT_MOTOR);
    shell_print(sh, "idle gate %.3f g (motor idle <g>), confirm %d windows (motor confirm <n>)",
                (double)idle_rms_g, confirm_threshold);
    shell_print(sh, "windows classified %u, idle %u, dropped %u, last confidence %.1f%%",
                windows_classified, windows_idle, windows_dropped, (double)last_confidence);
    shell_print(sh, "capture: windows %u, skipped %u, FIFO overflows %u, read errors %u, resets %u",
                st.windows, st.windows_skipped, st.fifo_overflows, st.read_errors, st.stream_resets);
    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    motor_cmds, SHELL_CMD(start, NULL, "Start motor monitoring", cmd_motor_start),
    SHELL_CMD(stop, NULL, "Stop motor monitoring", cmd_motor_stop),
    SHELL_CMD_ARG(idle, NULL, "Set the idle gate in g", cmd_motor_idle, 2, 0),
    SHELL_CMD_ARG(confirm, NULL, "Windows that must agree before the state changes",
                  cmd_motor_confirm, 2, 0),
    SHELL_CMD(show, NULL, "Show the motor monitoring state", cmd_motor_show), SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(motor, &motor_cmds, "Motor monitoring", NULL);
