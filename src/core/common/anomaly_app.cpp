/* Audio anomaly detection. The capture thread builds 2 s windows; the inference thread embeds
 * each on the AKD1500, scores it and sends the result to a connected phone as command 17. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include "akida.h"

extern "C" {
#include "akd_spi_flash_handler.h"
#include "anomaly_app.h"
#include "anomaly_core.h"
#include "audio/pdm_mic.h"
#include "ble_services/ble_frame.h"
#include "ble_services/ble_initialization.h"
#include "error.h"
#include "gpio/gpio.h"
#include "kws_app.h"
#include "led_init.h"
#include "model_slot.h"
#include "motor_app.h"
}

LOG_MODULE_REGISTER(anomaly_app, LOG_LEVEL_INF);

#define MAX_REFERENCE_ROWS 400
#define MICROPHONE_GAIN 0x48 /* the gain the model's training audio was recorded at */

/* The trailer ends the model's program data: body, then a 16-byte footer of "ANR1", u16 version
 * 1 or 2, u16 0, u32 body length and u32 body CRC. The body is the 44-byte fixed part, the
 * reference rows, a 2564-byte self test and, in version 2, 4 map bytes per row. Programming has
 * checked the whole data's CRC, so the body CRC is not read again. */
#define FOOTER_BYTES 16
#define FIXED_PART_BYTES 44
#define SELF_TEST_BYTES (ANOMALY_ROWS * ANOMALY_BANDS + 4)
BUILD_ASSERT(sizeof(anomaly_parameters_t) == FIXED_PART_BYTES, "the trailer's fixed part");
BUILD_ASSERT(CMD_ANOMALY_RESULT == 17, "anomaly_core.c writes the command as 17");
#define MAP_BYTES_PER_POINT 4   /* int16 x then int16 y, little-endian, 1/1024 of the limit */
#define MAP_POINTS_PER_FRAME 11 /* "18:", 88 hex characters and "\r" fill a 96-byte data part */

static const uint32_t model_input_dimensions[] = {ANOMALY_ROWS, ANOMALY_BANDS, 1};

/* running and model_ready change under state_lock, which the worker also holds while it scores
 * and sends, so nothing is sent after a stop returns. */
static K_MUTEX_DEFINE(state_lock);
static volatile bool running;
static volatile bool model_ready;
static uint8_t gain_before_start;

static anomaly_parameters_t parameters;
static int8_t reference_rows[MAX_REFERENCE_ROWS * ANOMALY_EMBEDDING_LENGTH];
static float reference_row_lengths[MAX_REFERENCE_ROWS];
static anomaly_detector_t detector;
static uint8_t map_points[MAX_REFERENCE_ROWS * MAP_BYTES_PER_POINT];
static uint16_t map_point_count; /* 0: no map */
static void map_work_handler(struct k_work* work);
static K_WORK_DEFINE(map_work, map_work_handler);

/* The capture thread owns the window under window_lock; the worker owns worker_input while
 * worker_busy is set. */
static K_MUTEX_DEFINE(window_lock);
static anomaly_window_t window;
static uint8_t captured_input[ANOMALY_ROWS][ANOMALY_BANDS];
static float captured_machine_gate;
static uint8_t __aligned(4) worker_input[ANOMALY_ROWS][ANOMALY_BANDS];
static float worker_machine_gate;
static atomic_t worker_busy;
static void score_work_handler(struct k_work* work);
static K_WORK_DEFINE(score_work, score_work_handler);

static bool parameters_are_valid(const anomaly_parameters_t* p) {
    const float* floats = &p->frame_scale_low;
    for (int i = 0; i < 9; i++) {
        if (!isfinite(floats[i])) {
            return false;
        }
    }
    return p->frame_scale_high > p->frame_scale_low && p->level_scale_high > p->level_scale_low &&
           p->threshold > 0.0f && p->embedding_length == ANOMALY_EMBEDDING_LENGTH &&
           p->reference_count >= 1 && p->reference_count <= MAX_REFERENCE_ROWS &&
           p->neighbour_count >= 1 && p->neighbour_count <= ANOMALY_MAX_NEIGHBOURS &&
           p->neighbour_count <= p->reference_count && p->median_window_count >= 1 &&
           p->median_window_count <= ANOMALY_MAX_MEDIAN_WINDOWS &&
           anomaly_machine_gate_band_count(p) > 0;
}

/* Reads the trailer's parameters and reference rows. 0 or -EIO.
 * Reuse: finding the body from the footer suits any model that ships data after its program
 * data. Move that part to model_slot when a second model has a trailer. */
static int load_trailer(const model_meta_t* meta, const model_data_meta_t* data_meta) {
    map_point_count = 0;
    if (data_meta->data_length < FOOTER_BYTES) {
        return -EIO;
    }
    const uint32_t footer_address = meta->flash_address + data_meta->data_length - FOOTER_BYTES;
    uint8_t footer[FOOTER_BYTES];
    spi_flash_read_helper_func(footer, footer_address, FOOTER_BYTES);
    const uint32_t version = sys_get_le16(footer + 4);
    const uint32_t body_length = sys_get_le32(footer + 8);
    if (memcmp(footer, "ANR1", 4) != 0 || (version != 1 && version != 2) ||
        sys_get_le16(footer + 6) != 0 || body_length < FIXED_PART_BYTES ||
        body_length > data_meta->data_length - FOOTER_BYTES) {
        LOG_ERR("anomaly model has no trailer");
        return -EIO;
    }
    const uint32_t body_address = footer_address - body_length;
    spi_flash_read_helper_func((uint8_t*)&parameters, body_address, FIXED_PART_BYTES);
    const uint32_t rows_bytes = (uint32_t)parameters.reference_count * ANOMALY_EMBEDDING_LENGTH;
    const uint32_t map_bytes =
        version == 2 ? (uint32_t)parameters.reference_count * MAP_BYTES_PER_POINT : 0;
    if (!parameters_are_valid(&parameters) ||
        body_length != FIXED_PART_BYTES + rows_bytes + SELF_TEST_BYTES + map_bytes) {
        LOG_ERR("anomaly model's trailer parameters are not valid");
        return -EIO;
    }
    spi_flash_read_helper_func((uint8_t*)reference_rows, body_address + FIXED_PART_BYTES,
                               rows_bytes);
    if (anomaly_detector_init(&detector, &parameters, reference_rows, reference_row_lengths) != 0) {
        LOG_ERR("anomaly model has a reference row of zeros");
        return -EIO;
    }
    if (map_bytes > 0) {
        spi_flash_read_helper_func(
            map_points, body_address + FIXED_PART_BYTES + rows_bytes + SELF_TEST_BYTES, map_bytes);
        map_point_count = parameters.reference_count;
    }
    return 0;
}

/* Programs the stored anomaly model and checks its shape and trailer. Caller holds state_lock.
 * 0, -ENOENT or -EIO. */
static int program_anomaly_model(void) {
    model_meta_t meta;
    model_data_meta_t data_meta;

    model_ready = false;
    int rc = model_slot_program_fixed_shape(MODEL_SLOT_ANOMALY, ANOMALY_ROWS, ANOMALY_BANDS,
                                            ANOMALY_EMBEDDING_LENGTH, &meta, &data_meta);
    if (rc != 0) {
        return rc;
    }
    model_slot_lock();
    rc = load_trailer(&meta, &data_meta);
    model_slot_unlock();
    model_ready = rc == 0;
    return rc;
}

/* Capture thread. A window that ends while the worker still holds the last one is dropped. */
static void consume_block(const int16_t* samples, size_t sample_count) {
    k_mutex_lock(&window_lock, K_FOREVER);
    if (running && anomaly_window_push(&window, &parameters, samples, sample_count, captured_input,
                                       &captured_machine_gate)) {
        if (atomic_cas(&worker_busy, 0, 1)) {
            memcpy(worker_input, captured_input, sizeof(worker_input));
            worker_machine_gate = captured_machine_gate;
            model_slot_submit(&score_work);
        } else {
            LOG_WRN("anomaly window dropped: the last one is still being scored");
        }
    }
    k_mutex_unlock(&window_lock);
}

/* Caller holds state_lock. Also clears anomaly detection's running inference on the LED. */
static void stop_listening(void) {
    stop_dmic();
    audio_set_block_consumer(NULL);
    audio_set_mic_gain(gain_before_start);
    running = false;
    led_set_inference(LED_INFERENCE_ANOMALY, false);
}

/* Sends a window's state to a phone that started a card. A window that could not be scored is
 * sent too, so the phone never goes on showing an older result as the current one. */
static void send_result(anomaly_state_t state) {
    char data_part[64];

    if (anomaly_format_result(&detector, state, data_part, sizeof(data_part)) > 0 &&
        is_ble_connected() && event_flag) {
        send_single_frame(data_part);
    }
}

/* Shows a detected anomaly on the LED, as fall detection shows a fall. */
static void show_anomaly(void) {
#ifdef CONFIG_AKIDATAG_BOARD
    led_set_state(LED_STATE_DETECTED);
    k_sem_give(&led_sem);
#endif
}

/* Caller holds state_lock. Embeds the window when the machine runs, decides, sends and shows an
 * anomaly on the LED. */
static void score_and_send_window(void) {
    static float embedding[ANOMALY_EMBEDDING_LENGTH];
    const float* embedding_or_null = NULL;

    if (model_slot_loaded() != MODEL_SLOT_ANOMALY) {
        /* Something else, such as the shell, programmed the AKD1500. Its user has the
         * microphone now, so only the consumer is cleared. */
        LOG_WRN("The AKD1500 no longer holds the anomaly model, anomaly detection stopped");
        audio_set_block_consumer(NULL);
        running = false;
        led_set_inference(LED_INFERENCE_ANOMALY, false);
        send_result(ANOMALY_STATE_NOT_SCORING);
        return;
    }
    if (anomaly_gate_is_open(&detector, worker_machine_gate)) {
        model_slot_lock();
        if (model_slot_loaded() == MODEL_SLOT_ANOMALY && model_ready) {
            akd_wake_get();
            if (akida_predict(&worker_input[0][0], (uint32_t*)model_input_dimensions, embedding,
                              sizeof(embedding)) == SUCCESS) {
                embedding_or_null = embedding;
            } else {
                LOG_ERR("anomaly inference failed");
            }
            akd_wake_put();
        }
        model_slot_unlock();
    }
    const anomaly_state_t state =
        anomaly_detector_decide(&detector, worker_machine_gate, embedding_or_null);
    send_result(state);
    if (state == ANOMALY_STATE_ANOMALY) {
        show_anomaly();
    }
}

static void score_work_handler(struct k_work* work) {
    ARG_UNUSED(work);
    k_mutex_lock(&state_lock, K_FOREVER);
    if (running) {
        score_and_send_window();
    }
    k_mutex_unlock(&state_lock);
    atomic_clear(&worker_busy);
}

/* Runs on the inference queue, so no result frame lands inside the reply, and holds state_lock,
 * so a start, stop or install waits for it. */
static void map_work_handler(struct k_work* work) {
    ARG_UNUSED(work);
    char data_part[96];

    k_mutex_lock(&state_lock, K_FOREVER);
    const int point_count = map_point_count;
    snprintf(data_part, sizeof(data_part), "%d:%d,%d;\r", CMD_ANOMALY_MAP, point_count,
             point_count > 0 ? parameters.median_window_count : 0);
    int rc = send_data_part_frame(point_count > 0 ? 1 : 0, 0, data_part);
    for (int point = 0, frame = 1; rc == 0 && point < point_count;
         point += MAP_POINTS_PER_FRAME, frame++) {
        const int points_in_frame = MIN(point_count - point, MAP_POINTS_PER_FRAME);
        char* end = data_part + sprintf(data_part, "%d:", CMD_ANOMALY_MAP);
        for (int i = 0; i < points_in_frame * MAP_BYTES_PER_POINT; i++) {
            end += sprintf(end, "%02x", map_points[point * MAP_BYTES_PER_POINT + i]);
        }
        strcpy(end, "\r");
        rc = send_data_part_frame(point + points_in_frame == point_count ? 3 : 2, frame, data_part);
    }
    k_mutex_unlock(&state_lock);
    if (rc != 0) {
        LOG_WRN("anomaly map reply stopped (%d)", rc);
    }
}

extern "C" void anomaly_app_send_map(void) {
    model_slot_submit(&map_work);
}

extern "C" int anomaly_app_start(void) {
    int rc = 0;

    /* Motor monitoring holds the AKD1500 until it is stopped. */
    motor_app_stop();

    k_mutex_lock(&state_lock, K_FOREVER);
    if (!running) {
        const bool loaded = model_slot_loaded() == MODEL_SLOT_ANOMALY && model_ready;
        model_meta_t stored;

        if (!loaded && !file_transfer_slot_has_model(MODEL_SLOT_ANOMALY, &stored)) {
            rc = -ENOENT;
        } else {
            kws_app_release();
            if (!loaded) {
                rc = program_anomaly_model();
            }
            if (rc == 0) {
                rc = anomaly_front_end_init();
            }
            if (rc == 0) {
                k_mutex_lock(&window_lock, K_FOREVER);
                memset(&window, 0, sizeof(window));
                anomaly_detector_init(&detector, &parameters, reference_rows,
                                      reference_row_lengths); /* the median starts again */
                k_mutex_unlock(&window_lock);
                gain_before_start = audio_get_mic_gain();
                /* Also configures the microphone when keyword spotting never did. */
                rc = audio_set_mic_gain(MICROPHONE_GAIN);
            }
            if (rc == 0) {
                audio_set_block_consumer(consume_block);
                dmic_capture_thread_start();
                running = true;
                rc = dmic_start();
                if (rc == 0) {
                    led_set_inference(LED_INFERENCE_ANOMALY, true);
                } else {
                    stop_listening();
                }
            }
        }
    }
    k_mutex_unlock(&state_lock);
    LOG_INF("anomaly detection %s (%d)", rc == 0 ? "running" : "not started", rc);
    return rc;
}

extern "C" void anomaly_app_stop(void) {
    k_mutex_lock(&state_lock, K_FOREVER);
    if (running) {
        stop_listening();
        LOG_INF("anomaly detection stopped");
    }
    k_mutex_unlock(&state_lock);
}

extern "C" int anomaly_app_install(void) {
    anomaly_app_stop();
    motor_app_stop();
    kws_app_release();
    k_mutex_lock(&state_lock, K_FOREVER);
    const int rc = program_anomaly_model();
    k_mutex_unlock(&state_lock);
    LOG_INF("anomaly model %s (%d)", rc == 0 ? "installed" : "not installed", rc);
    return rc;
}
