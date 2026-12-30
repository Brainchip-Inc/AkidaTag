
#include "ble_services/ble_initialization.h"
#include "ble_services/battery_service.h"
#include "ble_services/ble_frame.h"
#include "ble_services/kws_state_service.h"

#include "anomaly_app.h"
#include "anomaly_core.h"
#include "fall_app.h"
#include "motor_app.h"
#include "kws_app.h"
#include "kws_config.h"
#include "led_init.h"

#include <stdlib.h>

#include <hal/nrf_ficr.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>

LOG_MODULE_REGISTER(ble_initialization, CONFIG_LOG_DEFAULT_LEVEL);

#define DEVICE_NAME CONFIG_BT_DEVICE_NAME
#define DEVICE_NAME_LEN (sizeof(DEVICE_NAME) - 1)

#define CON_STATUS_LED DK_LED2
#define USER_LED DK_LED3
#define USER_BUTTON DK_BTN1_MSK
#define ACK_DONE 0xAA

/* ==================== FRAME PROTOCOL DEFINITIONS ====================
 * Frame types for single and multi-frame messages:
 *   FRAME_SINGLE   - Complete message fits in one frame
 *   FRAME_MF_START - First frame of multi-frame message
 *   FRAME_MF_MID   - Middle frame(s) of multi-frame message
 *   FRAME_MF_LAST  - Last frame of multi-frame message
 *
 * Frame format: "<frame_type>,<index>,<size>,<data>"
 *   - frame_type: 0-3 as defined above
 *   - index:      Sequence number (0-based)
 *   - size:       Length of data part
 *   - data:       Actual payload in format "<cmd>:<value>,\r"
 */

#define FRAME_SINGLE 0    // Single frame (complete message)
#define FRAME_MF_START 1  // Multi-frame start
#define FRAME_MF_MID 2    // Multi-frame middle
#define FRAME_MF_LAST 3   // Multi-frame last
#define FRAME_BUFFER_SIZE 128
#define MTU_FRAME_BUFFER_SIZE 244
#define DATA_PART_SIZE 96
#define MAX_NUS_RX_BUFFER_SIZE 245
#define NUM_STATES 3
#ifdef CONFIG_DK_BOARD
static bool app_button_state;

#endif

static struct bt_conn* current_conn = NULL;
static bool notifications_enabled = false;

/* NUS notifications handed to the stack that it has not yet passed to the
 * controller. */
static atomic_t nus_queued;

/* Longest send_frame() waits for a free notification buffer. Buffers free up
 * within a connection event or two, so only a stalled link reaches it. */
#define NUS_BUFFER_WAIT_MS 500

/* ==================== WAVEFORM STREAM STATE ====================
 * Tracks link quality for the binary PCM-envelope stream. If the peer
 * negotiates a small MTU or frames start being skipped, the firmware
 * auto-downshifts from 134-byte envelope frames to 70-byte decimation
 * frames. See send_pcm_wave() and wave_fallback_active(). */
#define WAVE_MAGIC 0x42
#define WAVE_HEADER_LEN 6
#define WAVE_ENV_N_SAMPLES 64 /* 32 min/max pairs */
#define WAVE_DEC_N_SAMPLES 32
#define WAVE_ENV_FRAME_LEN (WAVE_HEADER_LEN + WAVE_ENV_N_SAMPLES * 2)
#define WAVE_DEC_FRAME_LEN (WAVE_HEADER_LEN + WAVE_DEC_N_SAMPLES * 2)
#define WAVE_FALLBACK_SKIP_THRESHOLD 5
#define WAVE_FALLBACK_WINDOW 50
#define WAVE_RECOVER_CLEAN_FRAMES 100
#define WAVE_MTU_MIN_FOR_ENVELOPE 140
/* Waveform frames the stack may hold before the next one is skipped. */
#define WAVE_MAX_QUEUED 2

static bool wave_fallback = false;
static uint16_t wave_negotiated_mtu = 23; /* default ATT MTU until exchange */

/* ==================== LINK SPEED ====================
 * The fast link attends every connection event at 15 ms. The relaxed link,
 * CONFIG_BT_PERIPHERAL_PREF_*, may skip idle events: the controller still wakes
 * at the next event whenever it has data to send, so replies and keyword
 * results go out promptly in either mode. */
#define LINK_RELAX_DELAY_S 5

static const struct bt_le_conn_param link_fast_param = BT_LE_CONN_PARAM_INIT(12, 12, 0, 400);
static const struct bt_le_conn_param link_relaxed_param =
    BT_LE_CONN_PARAM_INIT(CONFIG_BT_PERIPHERAL_PREF_MIN_INT, CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
                          CONFIG_BT_PERIPHERAL_PREF_LATENCY, CONFIG_BT_PERIPHERAL_PREF_TIMEOUT);

/* enum ble_link_user bits of everything that currently needs the fast link. */
static atomic_t fast_link_users;

/* ==================== DEVICE INFORMATION ====================
 * FOR TESTING PURPOSES ONLY - Static data for initial development
 *
 * These values are currently hardcoded for testing and validation.
 * In future production versions,we have to change.
 */
static const char device_manufacturer[] = "AKIDA";
static const char device_type[] = "TYPE";
static const char device_version[] = "5.3";
static const char device_firmware[] = "1.2.3";

static const char app_name[] = "Keyword Spotting";
char description[244] = "Voice-activated wake word detection using microphone input";
uint16_t app_size = 128;

/* Application ids the phone names cards by, in CMD_APP_INFO and deploy payloads. */
static const char kws_app_id[] = "keyword";
static const char fall_app_id[] = "fall";

static const char fall_app_name[] = "Fall Detection";
static const char fall_app_description[] = "Detects a fall from the accelerometer and gyroscope";

static const char motor_app_id[] = "motor";
static const char motor_app_name[] = "Motor Monitoring";
static const char motor_app_description[] =
    "Judges a motor Normal or Abnormal from its vibration and rotation";

static const char anomaly_app_id[] = "anomaly";
static const char anomaly_app_name[] = "Anomaly Detection";
static const char anomaly_app_description[] = "Flags machine sound unlike its normal running";

char processor[] = "AKIDA_1500";
char model_version[] = "v1.1.0";
float pwr_con = 2.3f;
/* Defined in kws_inputs.cpp. First 10 entries (0..9) are the trained keywords
 * advertised to the phone app; entries 10..11 are "silence"/"unknown" and
 * 12..14 are edge-learning slots. */
extern const char* const kws_new_tags[];

/* Flag indicating whether deployment mode is active.
 * Set when CMD_DEPLOY_START is received and cleared on CMD_DEPLOY_STOP.
 */
uint8_t event_flag = FLAG_DISABLE;
/* Flag indicating whether PDM audio streaming is enabled.
 * Used to control real-time audio data transmission to the phone.
 */
uint8_t pdm_stream_flag = FLAG_DISABLE;

/* Flag set when phone enters main app page.
 * Enables app-specific features that should only run when user is actively
 * using the main application interface.
 */
uint8_t app_start_flag = FLAG_DISABLE;

/* Flag indicating whether battery current streaming is active or not.
 * When set, current values are sent to the phone in real-time.
 */
uint8_t current_stream_flag = FLAG_DISABLE;
/*==================== ADVERTISING DATA ====================
 * Manufacturer data is encoded in ASCII (hex values of characters)
 * instead of raw numeric values. This allows the mobile phone BLE application
 * to directly read and display in text form, without needing to convert from
 * binary to human-readable format
 * Format:
 *   - Bytes 0-1: BLE Protocol Version (e.g., "53" for 5.3)
 *   - Bytes 2-4: Firmware Version (e.g., "241" for v2.4.1)
 *   - Bytes 5-11: Chip ID (e.g., "AKD1500")
 */
uint8_t adv_manufacturer_data[] = {

    /* BLE Protocol Version (2 bytes) - BLE 5.3 */
    0x35,  // (decimal) 53 = ASCII '5'
    0x33,  // (decimal) 51 = ASCII '3'

    /* Firmware Version (3 bytes) - v0.0.0 */
    0x30,  // (decimal) 50 = ASCII '2'
    0x30,  // (decimal) 52 = ASCII '4'
    0x30,  // (decimal) 49 = ASCII '1'

    /* Chip ID - AKD1500 */
    0x41,  // (decimal) 65 = ASCII 'A'
    0x4B,  // (decimal) 75 = ASCII 'K'
    0x44,  // (decimal) 68 = ASCII 'D'
    0x31,  // (decimal) 49 = ASCII '1'
    0x35,  // (decimal) 53 = ASCII '5'
    0x30,  // (decimal) 48 = ASCII '0'
    0x30,  // (decimal) 48 = ASCII '0'
};

/* Stores the unique 64-bit hardware device ID read from the MCU.
 * Never advertised: it is a permanent serial, so putting it on the air would
 * defeat the rotating resolvable private address. It is reported only over the
 * encrypted, bonded connection and on the local serial console.
 */
static device_id_128_t device_id;

/* BLE advertising data including flags, device name, and manufacturer-specific
 * data */
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, DEVICE_NAME_LEN),
    BT_DATA(BT_DATA_MANUFACTURER_DATA, adv_manufacturer_data, sizeof(adv_manufacturer_data)),
};

/**
 * @brief Ask the phone for the fast link while anything needs it, else the relaxed one.
 *
 * Runs on the system workqueue, so requests never race each other, and asks only
 * when the link is not already in the wanted mode.
 */
static void apply_link_speed(struct k_work* work) {
    ARG_UNUSED(work);
    bool fast = atomic_get(&fast_link_users) != 0;
    const struct bt_le_conn_param* param = fast ? &link_fast_param : &link_relaxed_param;
    struct bt_conn_info info;

    if (!current_conn || bt_conn_get_info(current_conn, &info) != 0) {
        return;
    }
    if (info.le.interval >= param->interval_min && info.le.interval <= param->interval_max &&
        info.le.latency == param->latency) {
        return;
    }
    int err = bt_conn_le_param_update(current_conn, param);
    if (err) {
        LOG_WRN("Could not request the %s link (err %d)", fast ? "fast" : "relaxed", err);
        return;
    }
    LOG_INF("Requested the %s link", fast ? "fast" : "relaxed");
}

static K_WORK_DELAYABLE_DEFINE(link_speed_work, apply_link_speed);

void ble_link_hold_fast(enum ble_link_user user) {
    atomic_or(&fast_link_users, user);
    k_work_reschedule(&link_speed_work, K_NO_WAIT);
}

void ble_link_release_fast(enum ble_link_user user) {
    atomic_and(&fast_link_users, ~user);
    k_work_schedule(&link_speed_work, K_SECONDS(LINK_RELAX_DELAY_S));
}

/**
 * @brief Hand one NUS notification to the stack if it has a buffer free for it.
 *
 * @param buf Pointer to bytes to send
 * @param len Number of bytes
 * @return int 0 on success, -ENOMEM while every notification buffer is in use,
 *         -ENOTCONN when no phone is subscribed, else the stack's error
 */
static int nus_try_send(const uint8_t* buf, size_t len) {
    if (!current_conn || !notifications_enabled) {
        return -ENOTCONN;
    }
    if (atomic_get(&nus_queued) >= CONFIG_BT_ATT_TX_COUNT) {
        return -ENOMEM;
    }

    atomic_inc(&nus_queued);
    int err = bt_nus_send(current_conn, buf, len);
    if (err) {
        atomic_dec(&nus_queued);
    }
    return err;
}

/**
 * @brief Send an ASCII frame to the connected phone, waiting for a free buffer.
 *
 * Command replies are sent from the Bluetooth receive thread, a cooperative
 * thread in which the stack takes a notification buffer only if one is free.
 * The system workqueue frees each buffer as it passes the notification to the
 * controller, and runs only while this thread sleeps, so without the wait a
 * reply longer than the buffer pool loses its last frames.
 *
 * @param frame Null-terminated string to send
 * @return int 0 on success, negative error code on failure, -ENOMEM if no
 *         buffer was freed within NUS_BUFFER_WAIT_MS
 */
int send_frame(const char* frame) {
    size_t len = strlen(frame);
    int err = nus_try_send((const uint8_t*)frame, len);
    for (int waited_ms = 0; err == -ENOMEM && waited_ms < NUS_BUFFER_WAIT_MS; waited_ms++) {
        k_sleep(K_MSEC(1));
        err = nus_try_send((const uint8_t*)frame, len);
    }
    if (err == -ENOMEM) {
        LOG_ERR("No notification buffer freed within %d ms", NUS_BUFFER_WAIT_MS);
    } else if (err && err != -ENOTCONN) {
        LOG_ERR("NUS send failed (err %d)", err);
    }
    return err;
}

int send_data_part_frame(int frame_type, int frame_index, const char* data_part) {
    char frame[FRAME_BUFFER_SIZE];

    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", frame_type, frame_index, (int)strlen(data_part),
             data_part);
    return send_frame(frame);
}

int send_single_frame(const char* data_part) {
    return send_data_part_frame(FRAME_SINGLE, 0, data_part);
}

/**
 * @brief Parse an incoming frame from the phone
 *
 * Expected format: "<frame_type>,<index>,<size>,<command>"
 *
 * @param data Raw received data
 * @param frame Pointer to parsed_frame_t structure to fill
 * @return bool true if parsing successful, false otherwise
 */
static bool parse_incoming_frame(const char* data, parsed_frame_t* frame) {
    int ft, idx, sz, cmd;
    int parsed = sscanf(data, "%d,%d,%d,%d", &ft, &idx, &sz, &cmd);

    if (parsed != 4) {
        LOG_ERR("Failed to parse frame (got %d fields)\n", parsed);
        return false;
    }

    frame->frame_type = (uint8_t)ft;
    frame->index = (uint8_t)idx;
    frame->size = (uint8_t)sz;
    frame->command = (uint8_t)cmd;

    /* Locate the command-specific payload, which begins after "<cmd>:". The
     * frame format is "<ft>,<idx>,<sz>,<cmd>:<payload>\r". We skip past the 4th
     * comma and the numeric cmd to find the ':'. */
    const char* colon = strchr(data, ':');
    frame->payload = colon ? (colon + 1) : NULL;

    LOG_INF("frame_type=%d, index=%d, size=%d, command=%d, payload=\"%s\"\n", frame->frame_type,
            frame->index, frame->size, frame->command, frame->payload ? frame->payload : "");

    return true;
}

/**
 * @brief Send device information as multi-frame response
 *
 * Splits device info into multiple frames:
 *   Frame 1 (MF_START): Manufacturer
 *   Frame 2 (MF_MID):   Type
 *   Frame 3 (MF_MID):   Version
 *   Frame 4 (MF_MID):   Firmware
 *   Frame 5 (MF_LAST):  Device serial, 16 lowercase hex chars
 *
 * The serial is the permanent hardware ID, so it is reported here over the
 * encrypted, bonded connection instead of in the advertisement.
 *
 * Updates GATT characteristic with complete info.
 */
static void send_device_info_response(void) {
    char frame[FRAME_BUFFER_SIZE];
    char data_part[DATA_PART_SIZE];
    int err;
    uint8_t frame_index = 0;

    LOG_INF("SENDING DEVICE INFO (MULTI)      \n");

    /* Frame 1: MF-START - Manufacturer */
    int data_len =
        snprintf(data_part, sizeof(data_part), "%d:%s,\r", CMD_DEVICE_INFO, device_manufacturer);
    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", FRAME_MF_START, frame_index, data_len, data_part);
    LOG_INF("  Frame %d: data=\"%s\" (len=%d)\n", frame_index + 1, data_part, data_len);
    err = send_frame(frame);
    if (err) {
        LOG_ERR("Failed to send frame %d (err %d)", frame_index + 1, err);
        return;
    }
    frame_index++;

    /* Frame 2: MF-MID - Type */
    data_len = snprintf(data_part, sizeof(data_part), "%d:%s,\r", CMD_DEVICE_INFO, device_type);
    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", FRAME_MF_MID, frame_index, data_len, data_part);
    LOG_INF("  Frame %d: data=\"%s\" (len=%d)\n", frame_index + 1, data_part, data_len);
    err = send_frame(frame);
    if (err) {
        LOG_ERR("Failed to send frame %d (err %d)", frame_index + 1, err);
        return;
    }
    frame_index++;

    /* Frame 3: MF-MID - Version */
    data_len = snprintf(data_part, sizeof(data_part), "%d:%s,\r", CMD_DEVICE_INFO, device_version);
    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", FRAME_MF_MID, frame_index, data_len, data_part);
    LOG_INF("  Frame %d: data=\"%s\" (len=%d)\n", frame_index + 1, data_part, data_len);
    err = send_frame(frame);
    if (err) {
        LOG_ERR("Failed to send frame %d (err %d)", frame_index + 1, err);
        return;
    }
    frame_index++;

    /* Frame 4: MF-MID - Firmware */
    data_len = snprintf(data_part, sizeof(data_part), "%d:%s,\r", CMD_DEVICE_INFO, device_firmware);
    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", FRAME_MF_MID, frame_index, data_len, data_part);
    LOG_INF("  Frame %d: data=\"%s\" (len=%d)\n", frame_index + 1, data_part, data_len);
    err = send_frame(frame);
    if (err) {
        LOG_ERR("Failed to send frame %d (err %d)", frame_index + 1, err);
        return;
    }
    frame_index++;

    /* Frame 5: MF-LAST - Device serial. Only the populated 64-bit half is sent;
     * device_id.low is always zero padding. */
    data_len =
        snprintf(data_part, sizeof(data_part), "%d:%016llx,\r", CMD_DEVICE_INFO, device_id.high);
    snprintf(frame, sizeof(frame), "%d,%d,%d,%s", FRAME_MF_LAST, frame_index, data_len, data_part);
    LOG_INF("  Frame %d: data=\"%s\" (len=%d)\n", frame_index + 1, data_part, data_len);
    err = send_frame(frame);
    if (err) {
        LOG_ERR("Failed to send frame %d (err %d)", frame_index + 1, err);
        return;
    }
}
bool wave_fallback_active(void) {
    return wave_fallback;
}

/**
 * @brief Send a binary PCM waveform frame over NUS.
 *
 * Builds the 6-byte header + int16 LE payload described in the header doc for
 * send_pcm_wave(), then hands it to nus_try_send(), or skips it while the stack
 * still holds WAVE_MAX_QUEUED earlier notifications: the audio thread calls this
 * and must keep pace with the microphone rather than wait for the link. Tracks
 * skips and MTU across calls to flip wave_fallback between envelope and
 * decimation modes.
 *
 * Caller passes envelope data when n_samples=64 (32 interleaved min/max pairs)
 * or decimated samples when n_samples=32. The caller is responsible for
 * consulting wave_fallback_active() to decide which to send this block.
 */
void send_pcm_wave(const int16_t* samples, uint16_t n_samples) {
    if (!current_conn || !notifications_enabled) {
        return;
    }
    if (n_samples != WAVE_ENV_N_SAMPLES && n_samples != WAVE_DEC_N_SAMPLES) {
        LOG_WRN("send_pcm_wave: unsupported n_samples=%u", n_samples);
        return;
    }

    static uint8_t buf[WAVE_ENV_FRAME_LEN];
    static uint16_t seq = 0;
    static uint16_t frames_in_window = 0;
    static uint16_t skips_in_window = 0;
    static uint16_t clean_frames = 0;

    size_t frame_len = WAVE_HEADER_LEN + (size_t)n_samples * sizeof(int16_t);

    buf[0] = WAVE_MAGIC;
    buf[1] = (uint8_t)CMD_STREAM_WAVE;
    buf[2] = (uint8_t)(seq & 0xFF);
    buf[3] = (uint8_t)((seq >> 8) & 0xFF);
    buf[4] = (uint8_t)(n_samples & 0xFF);
    buf[5] = (uint8_t)((n_samples >> 8) & 0xFF);
    seq++;

    memcpy(&buf[WAVE_HEADER_LEN], samples, (size_t)n_samples * sizeof(int16_t));

    bool sent = atomic_get(&nus_queued) < WAVE_MAX_QUEUED && nus_try_send(buf, frame_len) == 0;

    frames_in_window++;
    if (sent) {
        clean_frames++;
    } else {
        skips_in_window++;
        clean_frames = 0;
    }

    if (frames_in_window >= WAVE_FALLBACK_WINDOW) {
        if (!wave_fallback && skips_in_window > WAVE_FALLBACK_SKIP_THRESHOLD) {
            LOG_WRN("wave: %u of the last %u frames skipped, downshift to decimation",
                    skips_in_window, WAVE_FALLBACK_WINDOW);
            wave_fallback = true;
        }
        frames_in_window = 0;
        skips_in_window = 0;
    }

    if (wave_fallback && clean_frames >= WAVE_RECOVER_CLEAN_FRAMES &&
        wave_negotiated_mtu >= WAVE_MTU_MIN_FOR_ENVELOPE) {
        LOG_INF("wave: link recovered, restoring envelope mode");
        wave_fallback = false;
        clean_frames = 0;
    }
}
/* ==================== LIVE VIBRATION STREAM ====================
 * Binary frame 'B', 0x0E, seq u16, n u16, n x int16 (little endian, milli-g),
 * n = MOTOR_VIB_FRAME, MOTOR_VIB_RATE_HZ samples per second. The IMU capture
 * thread only drops a frame into vib_msgq (never blocks, drops when full); this
 * thread does the BLE send, which can wait on the link. */
#define VIB_CMD 0x0E
#define VIB_FRAME_N 32 /* must equal MOTOR_VIB_FRAME in imu_motor.h */
#define VIB_FRAME_LEN (WAVE_HEADER_LEN + VIB_FRAME_N * 2)
#define VIB_SEND_TRIES 20

struct vib_item {
    int16_t s[VIB_FRAME_N];
};
K_MSGQ_DEFINE(vib_msgq, sizeof(struct vib_item), 8, 4);

static void vib_tx_thread(void* a, void* b, void* c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    static uint8_t buf[VIB_FRAME_LEN];
    uint16_t seq = 0;
    struct vib_item it;
    while (1) {
        k_msgq_get(&vib_msgq, &it, K_FOREVER);
        if (!current_conn || !notifications_enabled) {
            continue;
        }
        buf[0] = WAVE_MAGIC;
        buf[1] = VIB_CMD;
        buf[2] = (uint8_t)(seq & 0xFF);
        buf[3] = (uint8_t)(seq >> 8);
        buf[4] = (uint8_t)(VIB_FRAME_N & 0xFF);
        buf[5] = (uint8_t)(VIB_FRAME_N >> 8);
        seq++;
        memcpy(&buf[WAVE_HEADER_LEN], it.s, sizeof(it.s));
        /* Wait a little for a free notification buffer, then give the frame up. */
        for (int i = 0; i < VIB_SEND_TRIES; i++) {
            if (nus_try_send(buf, VIB_FRAME_LEN) == 0) {
                break;
            }
            k_msleep(5);
        }
    }
}
K_THREAD_DEFINE(vib_tx_tid, 1536, vib_tx_thread, NULL, NULL, NULL, 8, 0, 0);

void send_vib_wave(const int16_t* mg, uint16_t n) {
    if (n != VIB_FRAME_N || !current_conn || !notifications_enabled) {
        return;
    }
    struct vib_item it;
    memcpy(it.s, mg, sizeof(it.s));
    (void)k_msgq_put(&vib_msgq, &it, K_NO_WAIT); /* full: drop this frame */
}

#ifdef CONFIG_AKIDATAG_BOARD
/**
 * @brief Send current value data to phone for real-time monitoring
 *
 * Format: "<CMD_CURRENT_START>:<data_1_8>,<data_0_8>\r"
 * @param data Pointer to string containing current values to send
 */
void send_current_value(char* data) {
    char data_part[DATA_PART_SIZE];

    snprintf(data_part, sizeof(data_part), "%d:%s\r", CMD_CURRENT_START, data);

    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR("Failed to send (err=%d)\n", err);
    }
}
#endif
/**
 * @brief Send a command event frame over the communication channel.
 *
 * Constructs a framed message with the given command ID, label, and numeric
 * value, then transmits it via send_frame().
 *
 * Format: "<FRAME_SINGLE>,<seq>,<data_len>,<cmd>:<label>,<value>\r"
 * Example: "1,0,12,11:cat,0.91\r"
 *
 * @param cmd     Command ID to embed in the data part (e.g. CMD_DEPLOY_START).
 * @param label   Null-terminated string label (e.g. keyword, class name).
 * @param value   Numeric confidence or strength value (0.0 – 1.0 typical).
 */
void send_event(int cmd, const char* label, float value) {
    char data_part[DATA_PART_SIZE];

    /* Format data part: CMD:<label>,<value>\r */
    snprintf(data_part, sizeof(data_part), "%d:%s,%.2f\r", cmd, label, (double)value);

    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR("Failed to send event (cmd=%d label=%s err=%d)", cmd, label, err);
    } else {
        LOG_INF("Event sent: cmd=%d label=\"%s\" value=%.2f", cmd, label, (double)value);
    }
}
void send_fall_alert(const char* keyword, float fall_conf_pct, float kw_conf_pct,
                     const char* reason) {
    char data_part[DATA_PART_SIZE];
    const bool with_keyword = keyword != NULL && keyword[0] != '\0';
    const bool with_reason = reason != NULL && reason[0] != '\0';

    /* The longest this gets is about 55 bytes, well inside DATA_PART_SIZE. */
    int n;
    if (with_keyword) {
        n = snprintf(data_part, sizeof(data_part), "%d:fall+%s,%.2f,%.2f", CMD_FALL_ALERT, keyword,
                     (double)fall_conf_pct, (double)kw_conf_pct);
    } else {
        n = snprintf(data_part, sizeof(data_part), "%d:fall,%.2f,%.2f", CMD_FALL_ALERT,
                     (double)fall_conf_pct, 0.0);
    }
    if (n > 0 && (size_t)n < sizeof(data_part) && with_reason) {
        n += snprintf(data_part + n, sizeof(data_part) - (size_t)n, ",%s", reason);
    }
    if (n <= 0 || (size_t)n >= sizeof(data_part) - 1U) {
        LOG_ERR("Fall alert frame does not fit (%d bytes)", n);
        return;
    }
    data_part[n] = '\r';
    data_part[n + 1] = '\0';

    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR("Failed to send the fall alert (err=%d)", err);
    } else {
        LOG_INF("Fall alert sent: %s (fall %.2f%%, keyword %.2f%%, reason %s)",
                with_keyword ? keyword : "no keyword", (double)fall_conf_pct,
                (double)(with_keyword ? kw_conf_pct : 0.0f), with_reason ? reason : "-");
    }
}

/**
 * @brief Sends an acknowledgment response to the mobile app
 *
 * @param ack_code  Acknowledgment code for success
 * @param cmd       The command type being acknowledged (from command_type_t
 * enum)
 *
 * Frame format: [frame_type],[index],[size],[command]:[ack_code]\r
 *
 * @return void (errors are logged internally)
 */
static void send_ack(uint8_t ack_code, command_type_t cmd) {
    char data_part[DATA_PART_SIZE];

    snprintf(data_part, sizeof(data_part), "%d:%d\r", cmd, ack_code);

    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR(" Failed to send ACK (err=%d)\n", err);
    } else {
        LOG_INF(" Data part: \"%s\"\n", data_part);
        LOG_INF(" ACK Sent successfully\n");
    }
}

void send_imu_calibration(bool calibrated) {
    send_ack(calibrated ? 1 : 0, CMD_IMU_CALIBRATE);
}

/**
 * @brief Send values as one multi-frame burst, one "<cmd>:<value>," frame each.
 *
 * @param cmd     Command the burst answers.
 * @param values  Values in frame order, none containing ','.
 * @param count   Number of values, at least two.
 */
static void send_burst(command_type_t cmd, const char* const values[], int count) {
    for (int i = 0; i < count; i++) {
        char data_part[DATA_PART_SIZE];
        char frame[FRAME_BUFFER_SIZE];
        int frame_type = FRAME_MF_MID;
        if (i == 0) {
            frame_type = FRAME_MF_START;
        } else if (i == count - 1) {
            frame_type = FRAME_MF_LAST;
        }
        int data_len = snprintf(data_part, sizeof(data_part), "%d:%s,\r", cmd, values[i]);

        snprintf(frame, sizeof(frame), "%d,%d,%d,%s", frame_type, i, data_len, data_part);
        int err = send_frame(frame);
        if (err) {
            LOG_ERR("Failed to send frame %d of command %d (err %d)", i + 1, cmd, err);
            return;
        }
    }
}

/**
 * @brief Send one card of the CMD_APPS reply: name, description, model size in
 *        KB and application id.
 */
static void send_app_card(const char* name, const char* card_description, uint32_t size_kb,
                          const char* app_id) {
    char size[12];

    snprintf(size, sizeof(size), "%u", size_kb);
    const char* const values[] = {name, card_description, size, app_id};
    send_burst(CMD_APPS, values, ARRAY_SIZE(values));
}

static void send_fall_info(void);
static void send_anomaly_info(void);
static void send_motor_info(void);

/* The cards beside Keyword Spotting, which is the card a payload naming none of these means.
 * A new use case adds its row here. */
static const struct app_card {
    const char* id;
    const char* name;
    const char* card_description;
    int slot;
    int (*start)(void);
    void (*stop)(void);
    void (*send_info)(void);
} cards[] = {
    {fall_app_id, fall_app_name, fall_app_description, MODEL_SLOT_FALL, fall_app_start,
     fall_app_stop, send_fall_info},
    {anomaly_app_id, anomaly_app_name, anomaly_app_description, MODEL_SLOT_ANOMALY,
     anomaly_app_start, anomaly_app_stop, send_anomaly_info},
    {motor_app_id, motor_app_name, motor_app_description, MODEL_SLOT_MOTOR, motor_app_start,
     motor_app_stop, send_motor_info},
};

/**
 * @brief Send the CMD_APPS reply: the Keyword Spotting card, then each other
 *        card whose model is stored.
 *
 * An app that does not know a card maps it onto the keyword card, so a board
 * without that card's model sends no card for it.
 */
static void app_display(void) {
    model_meta_t stored;

    send_app_card(app_name, description, app_size, kws_app_id);
    ARRAY_FOR_EACH_PTR(cards, card) {
        if (file_transfer_slot_has_model(card->slot, &stored)) {
            send_app_card(card->name, card->card_description,
                          DIV_ROUND_UP(stored.total_length, 1024), card->id);
        }
    }
}

/**
 * @brief Find the card a command payload names.
 *
 * @param payload  Payload such as "fall" or "fall,1", or NULL.
 * @return The card, or NULL for Keyword Spotting.
 */
static const struct app_card* card_named(const char* payload) {
    ARRAY_FOR_EACH_PTR(cards, card) {
        size_t len = strlen(card->id);

        if (payload != NULL && strncmp(payload, card->id, len) == 0 &&
            (payload[len] == '\0' || payload[len] == ',' || payload[len] == '\r')) {
            return card;
        }
    }
    return NULL;
}

/**
 * @brief Stop every card in the table but one.
 *
 * @param card_to_keep  Card left as it is, or NULL to stop them all.
 */
static void stop_cards_except(const struct app_card* card_to_keep) {
    ARRAY_FOR_EACH_PTR(cards, card) {
        if (card != card_to_keep) {
            card->stop();
        }
    }
}

/**
 * @brief Send the CMD_APP_INFO reply for the Keyword Spotting card: model name,
 *        input shape, class count, keywords, edge learning support and
 *        application id.
 */
static void send_kws_info(void) {
    char shape[40];
    char keywords[DATA_PART_SIZE];
    int off = 0;

    snprintf(shape, sizeof(shape), "%u x %u x %u", kws_meta.input_shape[0], kws_meta.input_shape[1],
             kws_meta.input_shape[2]);
    /* The ten trained keywords; silence, unknown and the edge learning slots
     * follow them in kws_new_tags[]. */
    for (int i = 0; i < 10 && off < (int)sizeof(keywords); i++) {
        off +=
            snprintf(keywords + off, sizeof(keywords) - off, "%s%s", i ? ";" : "", kws_new_tags[i]);
    }
    /* 12 classes: the ten keywords, silence and unknown. */
    const char* const values[] = {
        "DS_CNN", shape, "12", keywords, kws_app_edge_learning_supported() ? "1" : "0", kws_app_id,
    };
    send_burst(CMD_APP_INFO, values, ARRAY_SIZE(values));
}

/**
 * @brief Send the CMD_APP_INFO reply for the Fall Detection card, in the same
 *        shape as the keyword one.
 */
static void send_fall_info(void) {
    const char* const values[] = {
        "DS_CNN",
        STRINGIFY(FALL_APP_WINDOW_LEN) " x " STRINGIFY(FALL_APP_FEATURES) " x 1",
        STRINGIFY(FALL_APP_CLASS_COUNT),
        FALL_APP_CLASS_LABELS,
        "0",
        fall_app_id,
    };
    send_burst(CMD_APP_INFO, values, ARRAY_SIZE(values));
}

/**
 * @brief Send the CMD_APP_INFO reply for the Anomaly Detection card.
 */
static void send_anomaly_info(void) {
    const char* const values[] = {
        anomaly_app_name,
        STRINGIFY(ANOMALY_ROWS) " x " STRINGIFY(ANOMALY_BANDS) " x 1",
        STRINGIFY(ANOMALY_APP_CLASS_COUNT),
        ANOMALY_APP_CLASS_LABELS,
        "0",
        anomaly_app_id,
    };
    send_burst(CMD_APP_INFO, values, ARRAY_SIZE(values));
}

/**
 * @brief Send the CMD_APP_INFO reply for the Motor Monitoring card.
 */
static void send_motor_info(void) {
    const char* const values[] = {
        motor_app_name,
        STRINGIFY(MOTOR_APP_INPUT_H) " x " STRINGIFY(MOTOR_APP_INPUT_W) " x 3",
        STRINGIFY(MOTOR_APP_CLASS_COUNT),
        MOTOR_APP_CLASS_LABELS,
        "0",
        motor_app_id,
    };
    send_burst(CMD_APP_INFO, values, ARRAY_SIZE(values));
}

/**
 * @brief Send "8:ERR:<reason>" for a card that could not be started.
 *
 * @param err  Error from starting it; -ENOENT means its model is not stored.
 */
static void send_deploy_error(int err) {
    char data_part[DATA_PART_SIZE];

    snprintf(data_part, sizeof(data_part), "%d:ERR:%s\r", CMD_DEPLOY_START,
             err == -ENOENT ? "no_model" : "failed");
    send_single_frame(data_part);
}

/**
 * @brief Start the card a CMD_DEPLOY_START payload names, stopping the other
 *        use cases, and reply.
 *
 * Starting Fall Detection is followed by its calibration state, so the phone
 * knows whether to ask for a calibration.
 *
 * @param payload  "<app_id>,1".
 */
static void deploy_start(const char* payload) {
    const struct app_card* card = card_named(payload);

    stop_cards_except(card);
    int err = card != NULL ? card->start() : kws_app_set_inference(true);
    if (err) {
        LOG_ERR("%s not started (err %d)", card != NULL ? card->id : kws_app_id, err);
        send_deploy_error(err);
        return;
    }
    event_flag = FLAG_ENABLE;
    send_ack(ACK_DONE, CMD_DEPLOY_START);
    if (card != NULL && card->id == fall_app_id) {
        send_imu_calibration(fall_app_is_calibrated());
    }
}

/* Performs a software-triggered cold reboot of the device.
 * This resets the system and restarts firmware execution from boot.
 */
static void restart_device(void) {
    sys_reboot(SYS_REBOOT_COLD);
}

/**
 * @brief Retrieve device ID from FICR.
 *
 * Reads the hardware DEVICEID registers and combines them into a
 * 128-bit structure. The 64-bit device identifier is stored in the
 * high field, while the low field is set to 0.
 *
 * @return uint128_t Device identifier.
 */
static void get_device_id(void) {
    uint32_t id0 = NRF_FICR->INFO.DEVICEID[0];
    uint32_t id1 = NRF_FICR->INFO.DEVICEID[1];

    device_id.high = ((uint64_t)id1 << 32) | id0;
    device_id.low = 0;
}

/* Emit the 6-frame CMD_CONFIG snapshot burst — shared by GET and post-RESET
 * replies. Matches the multi-frame style used by send_device_info_response()
 * / send_burst(): MF_START, four MF_MID, MF_LAST, one param per frame. */
static void send_config_response(void) {
    char frame[FRAME_BUFFER_SIZE];
    char data_part[DATA_PART_SIZE];
    char value_part[48];

    static const uint8_t frame_types[KWS_PARAM_COUNT] = {
        FRAME_MF_START, FRAME_MF_MID, FRAME_MF_MID, FRAME_MF_MID, FRAME_MF_MID, FRAME_MF_LAST,
    };

    LOG_INF("SENDING CONFIG SNAPSHOT (MULTI)\n");

    for (uint8_t i = 0; i < KWS_PARAM_COUNT; i++) {
        int vlen = kws_config_format((kws_param_id_t)i, value_part, sizeof(value_part));
        if (vlen < 0) {
            LOG_ERR("kws_config_format(%u) failed", i);
            return;
        }
        int data_len = snprintf(data_part, sizeof(data_part), "%d:%s\r", CMD_CONFIG, value_part);
        snprintf(frame, sizeof(frame), "%d,%u,%d,%s", frame_types[i], i, data_len, data_part);
        int err = send_frame(frame);
        if (err) {
            LOG_ERR("send_config_response frame %u err %d", i, err);
            return;
        }
    }
}

/* Single-frame ACK for a CMD_CONFIG SET result. err_reason is NULL on success
 * (→ "4:<id>:OK"), otherwise it's a short token ("ID","RANGE","PARSE","NVS").
 */
static void send_config_ack(kws_param_id_t id, const char* err_reason) {
    char data_part[DATA_PART_SIZE];

    if (err_reason == NULL) {
        snprintf(data_part, sizeof(data_part), "%d:%d:OK\r", CMD_CONFIG, (int)id);
    } else {
        snprintf(data_part, sizeof(data_part), "%d:%d:ERR:%s\r", CMD_CONFIG, (int)id, err_reason);
    }
    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR("send_config_ack err %d", err);
    }
}

/* Single-frame ACK for a CMD_CONFIG RESET — followed by the 6-frame snapshot
 * so the phone can refresh without a separate GET. */
static void send_config_reset_ack(void) {
    char data_part[DATA_PART_SIZE];

    snprintf(data_part, sizeof(data_part), "%d:RESET:OK\r", CMD_CONFIG);
    int err = send_single_frame(data_part);
    if (err) {
        LOG_ERR("send_config_reset_ack err %d", err);
    }
}

/* Map kws_cfg_err_t to the short wire token the phone switches on. */
static const char* cfg_err_to_str(kws_cfg_err_t err) {
    switch (err) {
        case KWS_CFG_OK:
            return NULL;
        case KWS_CFG_ERR_ID:
            return "ID";
        case KWS_CFG_ERR_RANGE:
            return "RANGE";
        case KWS_CFG_ERR_PARSE:
            return "PARSE";
        case KWS_CFG_ERR_NVS:
            return "NVS";
        default:
            return "UNKNOWN";
    }
}

/* CMD_CONFIG payload dispatcher. Payload is everything after "4:" in the
 * incoming frame (null-terminated, may have a trailing '\r').
 *
 * Shapes:
 *   "GET"                → reply with 6-frame snapshot
 *   "RESET"              → reset all to defaults, ACK + 6-frame snapshot
 *   "<param_id>:<value>" → set single param, single-frame ACK
 */
static void handle_config_command(const char* payload) {
    if (!payload) {
        LOG_ERR("CMD_CONFIG with empty payload");
        return;
    }

    if (strncmp(payload, "GET", 3) == 0) {
        send_config_response();
        return;
    }

    if (strncmp(payload, "RESET", 5) == 0) {
        kws_cfg_err_t err = kws_config_reset_to_defaults();
        if (err != KWS_CFG_OK && err != KWS_CFG_ERR_NVS) {
            LOG_ERR("kws_config_reset_to_defaults err %d", err);
        }
        send_config_reset_ack();
        send_config_response();
        return;
    }

    /* SET: "<param_id>:<value>" */
    char* sep = strchr(payload, ':');
    if (!sep) {
        LOG_ERR("CMD_CONFIG SET missing ':' in payload \"%s\"", payload);
        send_config_ack((kws_param_id_t)0, "PARSE");
        return;
    }

    char id_buf[8];
    size_t id_len = (size_t)(sep - payload);
    if (id_len == 0 || id_len >= sizeof(id_buf)) {
        send_config_ack((kws_param_id_t)0, "PARSE");
        return;
    }
    memcpy(id_buf, payload, id_len);
    id_buf[id_len] = '\0';

    char* endp = NULL;
    long id_l = strtol(id_buf, &endp, 10);
    if (endp == id_buf || *endp != '\0' || id_l < 0 || id_l >= KWS_PARAM_COUNT) {
        send_config_ack((kws_param_id_t)0, "ID");
        return;
    }
    kws_param_id_t id = (kws_param_id_t)id_l;

    /* The value runs from after ':' to '\r' / '\0'. kws_config_set_from_string
     * also strips trailing whitespace, so we don't need to copy — but we do
     * need a NUL-terminated buffer without the '\r'. */
    char value_buf[32];
    const char* val = sep + 1;
    size_t val_len = strlen(val);
    while (val_len > 0 &&
           (val[val_len - 1] == '\r' || val[val_len - 1] == '\n' || val[val_len - 1] == ' ')) {
        val_len--;
    }
    if (val_len == 0 || val_len >= sizeof(value_buf)) {
        send_config_ack(id, "PARSE");
        return;
    }
    memcpy(value_buf, val, val_len);
    value_buf[val_len] = '\0';

    kws_cfg_err_t rc = kws_config_set_from_string(id, value_buf);
    send_config_ack(id, cfg_err_to_str(rc));
}

/**
 * @brief Callback when data is received via NUS
 *
 * Parses the received frame and executes the appropriate command.
 *
 * @param conn Connection object
 * @param data Received data
 * @param len Length of received data
 */
static void nus_received_cb(struct bt_conn* conn, const uint8_t* const data, uint16_t len) {
    char received_data[MAX_NUS_RX_BUFFER_SIZE];

    if (len < sizeof(received_data)) {
        memcpy(received_data, data, len);
        received_data[len] = '\0';
    } else {
        memcpy(received_data, data, sizeof(received_data) - 1);
        received_data[sizeof(received_data) - 1] = '\0';
    }

    LOG_INF("\nReceived %u bytes: \"%s\"\n", len, received_data);

    /* Parse the frame */
    parsed_frame_t frame;
    if (!parse_incoming_frame(received_data, &frame)) {
        LOG_ERR("Invalid frame format\n");
        return;
    }

    /* Handle based on command type */
    switch (frame.command) {
        case CMD_APPS:
            LOG_INF("APPS command received\n");
            app_display();
            app_start_flag = FLAG_ENABLE;
            break;

        case CMD_BATTERY:
            LOG_INF("BATTERY command received\n");
            battery_service_send(CMD_BATTERY);
            break;

        case CMD_DEVICE_INFO:
            LOG_INF("DEVICE_INFO command received\n");
            send_device_info_response();
            break;
        case CMD_APP_INFO:
            LOG_INF("APP INFO command received\n");
            if (card_named(frame.payload) != NULL) {
                card_named(frame.payload)->send_info();
            } else {
                send_kws_info();
            }
            break;
        case CMD_CONFIG:
            LOG_INF("CONFIG command received\n");
            handle_config_command(frame.payload);
            break;
        case CMD_DEPLOY_START:
            LOG_INF("DEPLOY START command received\n");
            deploy_start(frame.payload);
            break;
        case CMD_STREAM_START:
            LOG_INF("STREAM START command received\n");
            current_stream_flag = FLAG_DISABLE;
            pdm_stream_flag = FLAG_ENABLE;
            ble_link_hold_fast(BLE_LINK_STREAM);
            break;
        case CMD_DEPLOY_STOP:
            LOG_INF("DEPLOY STOP command received\n");
            event_flag = FLAG_DISABLE;
            if (card_named(frame.payload) != NULL) {
                card_named(frame.payload)->stop();
            } else {
                kws_app_set_inference(false);
            }
            send_ack(ACK_DONE, CMD_DEPLOY_STOP);
            break;
        case CMD_STREAM_STOP:
            LOG_INF("STREAM STOP command received\n");
            pdm_stream_flag = FLAG_DISABLE;
            ble_link_release_fast(BLE_LINK_STREAM);
            send_ack(ACK_DONE, CMD_STREAM_STOP);
            break;
        case CMD_CURRENT_START:
            LOG_INF("STREAM CURRENT START command received\n");
            pdm_stream_flag = FLAG_DISABLE;
            ble_link_release_fast(BLE_LINK_STREAM);
            /* Sampler runs continuously; this only enables BLE streaming of it. */
            current_stream_flag = FLAG_ENABLE;
            break;
        case CMD_CURRENT_STOP:
            LOG_INF("STREAM CURRENT STOP command received\n");
            current_stream_flag = FLAG_DISABLE;
            send_ack(ACK_DONE, CMD_CURRENT_STOP);
            break;
        case CMD_KWS_STATE:
            LOG_INF("KWS STATE command received\n");
            kws_state_handle_command(frame.payload);
            break;
        case CMD_IMU_CALIBRATE:
            LOG_INF("IMU CALIBRATE command received\n");
            fall_app_calibrate();
            break;
        case CMD_ANOMALY_MAP:
            LOG_INF("ANOMALY MAP command received\n");
            anomaly_app_send_map();
            break;
        case CMD_RESET:
            LOG_INF("RESET command received\n");
            send_ack(ACK_DONE, CMD_RESET);
            /* Delay to ensure ACK is transmitted over BLE */
            k_sleep(K_MSEC(200));
            restart_device();
            break;
        default:
            LOG_INF("Command %d not implemented\n", frame.command);
            break;
    }
}

/**
 * @brief Callback when data has been sent via NUS
 *
 * Counts a notification the stack has passed to the controller.
 *
 * @param conn Connection object
 */
static void nus_sent_cb(struct bt_conn* conn) {
    atomic_dec(&nus_queued);
}

/**
 * @brief Callback when NUS notifications are enabled/disabled
 *
 * @param status New notification status
 */
static void nus_send_enabled_cb(enum bt_nus_send_status status) {
    if (status == BT_NUS_SEND_STATUS_ENABLED) {
        notifications_enabled = true;
        LOG_INF("  NUS NOTIFICATIONS ENABLED       \n");
        LOG_INF("  Ready to receive commands!\n\n");
    } else {
        notifications_enabled = false;
        LOG_INF("\nNotifications DISABLED\n\n");
    }
}

static struct bt_nus_cb nus_callbacks = {
    .received = nus_received_cb,
    .sent = nus_sent_cb,
    .send_enabled = nus_send_enabled_cb,
};

/**
 * @brief MTU exchange completion callback.
 *
 * Records the negotiated MTU and proactively forces wave_fallback=true if the
 * resulting payload is too small for the 134-byte envelope frame. Peer can
 * reject the request, in which case we stay at the default 23-byte ATT MTU.
 */
static void mtu_exchange_cb(struct bt_conn* conn, uint8_t err,
                            struct bt_gatt_exchange_params* params) {
    ARG_UNUSED(params);
    if (err) {
        LOG_WRN("MTU exchange failed (err %u)", err);
        wave_fallback = true;
        return;
    }
    wave_negotiated_mtu = bt_gatt_get_mtu(conn);
    LOG_INF("MTU exchanged: %u bytes", wave_negotiated_mtu);
    if (wave_negotiated_mtu < WAVE_MTU_MIN_FOR_ENVELOPE) {
        LOG_WRN("MTU %u < %u, starting wave stream in decimation fallback", wave_negotiated_mtu,
                WAVE_MTU_MIN_FOR_ENVELOPE);
        wave_fallback = true;
    } else {
        wave_fallback = false;
    }
}

static struct bt_gatt_exchange_params mtu_exchange_params;

/* Link-param update callbacks: diagnostic only. Auto-updates are enabled in
 * prj.conf (CONFIG_BT_AUTO_PHY_UPDATE, CONFIG_BT_AUTO_DATA_LEN_UPDATE) so the
 * requests are issued by the stack; we just log the outcome here. */
static void le_param_updated_cb(struct bt_conn* conn, uint16_t interval, uint16_t latency,
                                uint16_t timeout) {
    ARG_UNUSED(conn);
    LOG_INF(
        "Conn params updated: interval=%u (%u.%02u ms), latency=%u, "
        "timeout=%u",
        interval, (interval * 125) / 100, (interval * 125) % 100, latency, timeout);
}

static void le_phy_updated_cb(struct bt_conn* conn, struct bt_conn_le_phy_info* param) {
    ARG_UNUSED(conn);
    LOG_INF("PHY updated: tx=%u, rx=%u", param->tx_phy, param->rx_phy);
}

static void le_data_len_updated_cb(struct bt_conn* conn, struct bt_conn_le_data_len_info* info) {
    ARG_UNUSED(conn);
    LOG_INF("Data length updated: tx_max_len=%u, rx_max_len=%u", info->tx_max_len,
            info->rx_max_len);
}

static void connected_ble(struct bt_conn* conn, uint8_t err) {
    if (err) {
        LOG_ERR("Connection failed (err 0x%02x)\n", err);
        return;
    }
    led_set_state(LED_STATE_BLE_CONNECTED);
    ble_connection_callback(BLE_CONNECTED);
    /* The controller stops connectable advertising once a central connects. */
    led_set_advertising(false);
    LOG_INF("connected_ble\n");
    current_conn = bt_conn_ref(conn);

    /* Reset waveform stream link-quality state for this fresh connection.
     * The real values land once MTU exchange / link-param updates complete. */
    wave_fallback = false;
    wave_negotiated_mtu = 23;
    /* The stack drops the sent callback of anything still queued when a link
     * goes down, so the count cannot be carried over. */
    atomic_set(&nus_queued, 0);

    /* Peripheral-initiated MTU exchange. Centrals usually initiate this on their
     * own on Android/iOS, but asking here guarantees it happens before we start
     * streaming waveform data, and lets mtu_exchange_cb set wave_fallback
     * proactively if the negotiated MTU is too small. */
    mtu_exchange_params.func = mtu_exchange_cb;
    int mtu_err = bt_gatt_exchange_mtu(conn, &mtu_exchange_params);
    if (mtu_err) {
        LOG_WRN("bt_gatt_exchange_mtu() request failed (err %d)", mtu_err);
    }

#ifdef CONFIG_BT_ENCRYPTION_EN
    char addr[BT_ADDR_LE_STR_LEN];
    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    // FORCE SECURITY UPGRADE TO LEVEL 4
    err = bt_conn_set_security(conn, BT_SECURITY_L4);
    if (err) {
        LOG_ERR("Failed to set security (err %d)\n", err);
    } else {
        LOG_INF("Security level 4 requested - pairing should start\n");
    }
#endif
}

static void disconnected_ble(struct bt_conn* conn, uint8_t reason) {
    LOG_INF("Disconnected_ble (reason %u)\n", reason);

    if (current_conn) {
        bt_conn_unref(current_conn);
        current_conn = NULL;
    }
#ifdef CONFIG_DK_BOARD
    dk_set_led_off(CON_STATUS_LED);
#endif
    led_set_state(LED_STATE_NORMAL_APP);
    ble_connection_callback(BLE_NOT_CONNECTED);
    app_start_flag = FLAG_DISABLE;
    pdm_stream_flag = FLAG_DISABLE;
    atomic_clear(&fast_link_users);
    event_flag = FLAG_DISABLE;
    stop_cards_except(NULL);
#ifdef CONFIG_AKIDATAG_BOARD
    battery_service_on_disconnect();
#endif
}

#ifdef CONFIG_BT_LBS_SECURITY_ENABLED
static void security_changed(struct bt_conn* conn, bt_security_t level, enum bt_security_err err) {
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    if (!err) {
        LOG_INF("Security changed: %s level %u\n", addr, level);
    } else {
        LOG_ERR("Security failed: %s level %u err %d\n", addr, level, err);
    }
}
#endif

static void recycled_cb(void) {
    int err = bt_le_adv_start(BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, BT_GAP_ADV_FAST_INT_MIN_2,
                                              BT_GAP_ADV_FAST_INT_MAX_2, NULL),
                              ad, ARRAY_SIZE(ad), NULL, 0);
    led_set_advertising(err == 0);
    if (err) {
        LOG_ERR("Advertising restart failed (err %d)\n", err);
    } else {
        LOG_INF("Advertising restarted\n");
    }
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
    .connected = connected_ble,
    .disconnected = disconnected_ble,
    .recycled = recycled_cb,
    .le_param_updated = le_param_updated_cb,
    .le_phy_updated = le_phy_updated_cb,
    .le_data_len_updated = le_data_len_updated_cb,
#ifdef CONFIG_BT_LBS_SECURITY_ENABLED
    .security_changed = security_changed,
#endif
};

#if defined(CONFIG_BT_LBS_SECURITY_ENABLED)
static void auth_passkey_display(struct bt_conn* conn, unsigned int passkey) {
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    LOG_INF("Passkey for %s: %06u\n", addr, passkey);
}

static void auth_cancel(struct bt_conn* conn) {
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    LOG_INF("Pairing cancelled: %s\n", addr);
}

static void pairing_complete(struct bt_conn* conn, bool bonded) {
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    LOG_INF("Pairing completed: %s, bonded: %d\n", addr, bonded);
}

static void pairing_failed(struct bt_conn* conn, enum bt_security_err reason) {
    char addr[BT_ADDR_LE_STR_LEN];

    bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));

    LOG_INF("Pairing failed conn: %s, reason %d\n", addr, reason);
}

static struct bt_conn_auth_cb conn_auth_callbacks = {
    .passkey_display = auth_passkey_display,
    .cancel = auth_cancel,
};

static struct bt_conn_auth_info_cb conn_auth_info_callbacks = {.pairing_complete = pairing_complete,
                                                               .pairing_failed = pairing_failed};
#else
static struct bt_conn_auth_cb conn_auth_callbacks;
static struct bt_conn_auth_info_cb conn_auth_info_callbacks;
#endif
#ifdef CONFIG_DK_BOARD
static void app_led_cb(bool led_state) {
    dk_set_led(USER_LED, led_state);
}

static bool app_button_cb(void) {
    return app_button_state;
}

static struct bt_lbs_cb lbs_callbacs = {
    .led_cb = app_led_cb,
    .button_cb = app_button_cb,
};

static void button_changed(uint32_t button_state, uint32_t has_changed) {
    if (has_changed & USER_BUTTON) {
        uint32_t user_button_state = button_state & USER_BUTTON;

        bt_lbs_send_button_state(user_button_state);
        app_button_state = user_button_state ? true : false;
    }
}

static int init_button(void) {
    int err;

    err = dk_buttons_init(button_changed);
    if (err) {
        LOG_ERR("Cannot init buttons (err: %d)\n", err);
    }

    return err;
}

#endif

int ble_init(void)

{
    int err;

    LOG_INF("BLE Initialization \n");

#ifdef CONFIG_DK_BOARD

    err = dk_leds_init();
    if (err) {
        LOG_ERR("LEDs init failed (err %d)\n", err);
        return -1;
    }

    err = init_button();
    if (err) {
        LOG_INF("Button init failed (err %d)\n", err);
        return -1;
    }

#endif

    if (IS_ENABLED(CONFIG_BT_LBS_SECURITY_ENABLED)) {
        err = bt_conn_auth_cb_register(&conn_auth_callbacks);
        if (err) {
            LOG_ERR("Failed to register authorization callbacks.\n");
            return -1;
        }

        err = bt_conn_auth_info_cb_register(&conn_auth_info_callbacks);
        if (err) {
            LOG_ERR("Failed to register authorization info callbacks.\n");
            return -1;
        }
        LOG_INF("BLE Security is enabled");

        LOG_INF("with Passkey");

    } else {
        LOG_INF("without Passkey");
    }

    err = bt_enable(NULL);
    if (err) {
        LOG_ERR("Bluetooth init failed (err %d)\n", err);
        return -1;
    }

    LOG_INF("Bluetooth initialized\n");

    err = bt_nus_init(&nus_callbacks);
    if (err) {
        LOG_ERR("NUS init failed (err %d)\n", err);
        return -1;
    }
    LOG_INF("NUS initialized\n");
    kws_state_service_init();
    if (IS_ENABLED(CONFIG_SETTINGS)) {
        settings_load_subtree("bt");
        settings_load_subtree("boot");
    }

#ifdef CONFIG_DK_BOARD
    err = bt_lbs_init(&lbs_callbacs);
    if (err) {
        LOG_ERR("Failed to init LBS (err:%d)\n", err);
        return -1;
    }
#endif
    get_device_id();
    err = bt_le_adv_start(BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, BT_GAP_ADV_FAST_INT_MIN_2,
                                          BT_GAP_ADV_FAST_INT_MAX_2, NULL),
                          ad, ARRAY_SIZE(ad), NULL, 0);
    if (err) {
        LOG_ERR("Advertising failed to start (err %d)\n", err);
        return -1;
    }

    LOG_INF("Advertising successfully started\n");
    led_set_advertising(true);
    return 0;
}

static int cmd_get_device_id(const struct shell* shell, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    get_device_id();

    shell_print(shell, "Device ID: 0x%016llx%016llx", device_id.high, device_id.low);

    return 0;
}
SHELL_CMD_REGISTER(device_id, NULL, "Print device ID", cmd_get_device_id);