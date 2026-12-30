/* The voice check after a fall, see fall_alert.h. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>

extern "C" {
#include "ble_services/ble_initialization.h"
#include "ble_services/file_transfer.h"
#include "fall_alert.h"
#include "fall_app.h"
#include "kws_app.h"
#include "led_init.h"

void reset_stale_inference_data(void);
}

LOG_MODULE_REGISTER(fall_alert, LOG_LEVEL_INF);

/* Time after the swap, before the listening window opens, so audio captured while swapping cannot
 * count. */
#ifndef FALL_ALERT_START_MS
#define FALL_ALERT_START_MS 300
#endif
/* How long the board listens for a keyword. */
#ifndef FALL_ALERT_WINDOW_MS
#define FALL_ALERT_WINDOW_MS 3000
#endif
/* From the fall on: the longest the phone waits for the decision, swap included. */
#ifndef FALL_ALERT_HOLD_MS
#define FALL_ALERT_HOLD_MS 90000
#endif
#define FALL_ALERT_WQ_STACK_SIZE 6144
#define FALL_ALERT_WQ_PRIORITY 6

/* The keywords that count as a call for help. A keyword the user taught edge learning counts too
 * when it is named like one. */
static const char* const help_keywords[] = {"help", "sos", "emergency"};

enum alert_state {
    ST_IDLE = 0,
    ST_SWAPPING,   /* fall held, swapping to the keyword model */
    ST_WAIT_START, /* keyword model up, waiting the start time */
    ST_LISTENING,  /* window open */
    ST_FINALIZING, /* decided, sending and swapping back */
};

enum alert_reason { REASON_KEYWORD = 0, REASON_WINDOW_END, REASON_HOLD_TIMEOUT, REASON_SWAP_FAIL };

static bool enabled = true;
static uint32_t start_ms = FALL_ALERT_START_MS;
static uint32_t window_ms = FALL_ALERT_WINDOW_MS;
static uint32_t hold_ms = FALL_ALERT_HOLD_MS;

static atomic_t state = ATOMIC_INIT(ST_IDLE);
/* Bumped on every begin and every cancel. A worker that finds another value than the one it
 * started with has been cancelled and stops quietly. */
static atomic_t generation = ATOMIC_INIT(0);
static uint32_t run_generation;

/* Written by the context that won the move into ST_FINALIZING, read by the finalize work. */
static float fall_confidence;
static char keyword[24];
static float keyword_confidence;
static volatile int reason = REASON_WINDOW_END;

static struct k_work_q alert_queue;
K_THREAD_STACK_DEFINE(alert_stack, FALL_ALERT_WQ_STACK_SIZE);
static struct k_work start_work;
static struct k_work finalize_work;
static struct k_work_delayable open_work;
static struct k_work_delayable window_work;
static struct k_work_delayable hold_work;
static atomic_t queue_started;

static inline bool generation_is_current(uint32_t gen) {
    return (uint32_t)atomic_get(&generation) == gen;
}

static bool is_help_keyword(const char* label) {
    for (size_t i = 0; i < ARRAY_SIZE(help_keywords); i++) {
        if (label != NULL && strcasecmp(label, help_keywords[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Move from any state before the decision into ST_FINALIZING, for the outcomes that have nothing to
 * record besides the reason. Returns true when this caller won the move. */
static bool decide_fall_only(int why) {
    const atomic_val_t from[] = {ST_SWAPPING, ST_WAIT_START, ST_LISTENING};
    for (size_t i = 0; i < ARRAY_SIZE(from); i++) {
        if (atomic_cas(&state, from[i], ST_FINALIZING)) {
            reason = why;
            k_work_submit_to_queue(&alert_queue, &finalize_work);
            return true;
        }
    }
    return false;
}

static void start_handler(struct k_work* work) {
    ARG_UNUSED(work);
    const uint32_t gen = run_generation;

    fall_app_pause();
    LOG_INF("fall alert: swapping to the keyword model");
    int rc = kws_app_start();
    if (!generation_is_current(gen)) {
        return; /* cancelled while swapping */
    }
    if (rc != 0) {
        LOG_ERR("fall alert: keyword swap failed (%d), reporting the fall without a keyword", rc);
        decide_fall_only(REASON_SWAP_FAIL);
        return;
    }
    /* Losing this move means the hold timer already decided. */
    if (!atomic_cas(&state, ST_SWAPPING, ST_WAIT_START)) {
        return;
    }
    LOG_INF("fall alert: keyword model ready, start time %u ms", (unsigned)start_ms);
    k_work_schedule_for_queue(&alert_queue, &open_work, K_MSEC(start_ms));
}

static void open_handler(struct k_work* work) {
    ARG_UNUSED(work);
    if (!atomic_cas(&state, ST_WAIT_START, ST_LISTENING)) {
        return;
    }
    /* Only speech inside the window may count. */
    reset_stale_inference_data();
    LOG_INF("fall alert: listening for help, sos or emergency (%u ms)", (unsigned)window_ms);
    k_work_schedule_for_queue(&alert_queue, &window_work, K_MSEC(window_ms));
}

static void window_handler(struct k_work* work) {
    ARG_UNUSED(work);
    if (decide_fall_only(REASON_WINDOW_END)) {
        LOG_INF("fall alert: window ended, no keyword");
    }
}

static void hold_handler(struct k_work* work) {
    ARG_UNUSED(work);
    if (decide_fall_only(REASON_HOLD_TIMEOUT)) {
        LOG_WRN("fall alert: hold timer expired (%u ms)", (unsigned)hold_ms);
    }
}

/* Decided: send the one message, then swap back to the fall model. */
static void finalize_handler(struct k_work* work) {
    ARG_UNUSED(work);
    const uint32_t gen = run_generation;

    if (!generation_is_current(gen)) {
        return;
    }
    k_work_cancel_delayable(&open_work);
    k_work_cancel_delayable(&window_work);
    k_work_cancel_delayable(&hold_work);

    /* The keyword pipeline must not run on a mesh about to hold the fall model. */
    kws_app_stop();

    const bool with_keyword = reason == REASON_KEYWORD;
    const char* token = with_keyword                     ? "kw"
                        : reason == REASON_WINDOW_END    ? "window"
                        : reason == REASON_HOLD_TIMEOUT  ? "hold"
                                                         : "swap";
    /* Sent before the swap back, which takes seconds. */
    if (is_ble_connected() && event_flag) {
        send_fall_alert(with_keyword ? keyword : NULL, fall_confidence, keyword_confidence, token);
    } else {
        LOG_WRN("fall alert (%s): the phone is not connected, nothing sent", token);
    }

    /* One retry: fall detection must not stay down. */
    kws_app_release();
    int rc = fall_app_resume();
    if (rc != 0) {
        LOG_ERR("fall alert: swap back to the fall model failed (%d), retrying", rc);
        rc = fall_app_resume();
        if (rc != 0) {
            LOG_ERR("fall alert: fall detection is NOT running (%d)", rc);
        }
    }
    if (!generation_is_current(gen)) {
        return;
    }
    if (atomic_cas(&state, ST_FINALIZING, ST_IDLE)) {
        LOG_INF("fall alert: back on the fall model, alert closed");
    }
}

static void queue_init(void) {
    if (!atomic_cas(&queue_started, 0, 1)) {
        return;
    }
    k_work_queue_init(&alert_queue);
    k_work_queue_start(&alert_queue, alert_stack, K_THREAD_STACK_SIZEOF(alert_stack),
                       FALL_ALERT_WQ_PRIORITY, NULL);
    k_thread_name_set(&alert_queue.thread, "fall_alert");
    k_work_init(&start_work, start_handler);
    k_work_init(&finalize_work, finalize_handler);
    k_work_init_delayable(&open_work, open_handler);
    k_work_init_delayable(&window_work, window_handler);
    k_work_init_delayable(&hold_work, hold_handler);
}

extern "C" bool fall_alert_on_fall(float confidence_pct) {
    if (!enabled) {
        return false;
    }
    if (atomic_get(&state) != ST_IDLE) {
        return true; /* the phone gets one message per alert, not one per detection */
    }
    /* Nobody to tell, or nothing to listen with: report it the plain way. */
    model_meta_t stored;
    if (!(is_ble_connected() && event_flag) ||
        !file_transfer_slot_has_model(MODEL_SLOT_KWS, &stored) || kws_app_is_running()) {
        return false;
    }

    queue_init();
    if (!atomic_cas(&state, ST_IDLE, ST_SWAPPING)) {
        return true;
    }
    fall_confidence = confidence_pct;
    keyword[0] = '\0';
    keyword_confidence = 0.0f;
    reason = REASON_WINDOW_END;
    run_generation = (uint32_t)atomic_inc(&generation) + 1U;

    LOG_INF("fall alert: fall detected (%.1f%%), alert held, hold timer %u ms",
            (double)confidence_pct, (unsigned)hold_ms);
    k_work_schedule_for_queue(&alert_queue, &hold_work, K_MSEC(hold_ms));
    k_work_submit_to_queue(&alert_queue, &start_work);
    return true;
}

extern "C" bool fall_alert_on_keyword(const char* label, float confidence_pct) {
    const atomic_val_t st = atomic_get(&state);
    if (st == ST_IDLE) {
        return false;
    }
    /* Anything heard before the window opens, after it closed, or that is not a call for help is
     * swallowed: nothing is sent on its own while an alert is open. */
    if (st == ST_LISTENING && is_help_keyword(label) &&
        atomic_cas(&state, ST_LISTENING, ST_FINALIZING)) {
        strncpy(keyword, label, sizeof(keyword) - 1);
        keyword[sizeof(keyword) - 1] = '\0';
        keyword_confidence = confidence_pct;
        reason = REASON_KEYWORD;
        LOG_INF("fall alert: \"%s\" heard (%.1f%%)", keyword, (double)confidence_pct);
        k_work_submit_to_queue(&alert_queue, &finalize_work);
    }
    return true;
}

extern "C" void fall_alert_cancel(void) {
    if (!atomic_get(&queue_started) || atomic_get(&state) == ST_IDLE) {
        return;
    }
    struct k_work_sync sync;

    /* Invalidate any worker in flight, stop the timers and wait for the swap that may be running.
     * No message is sent for an abandoned alert. */
    atomic_inc(&generation);
    k_work_cancel_delayable(&open_work);
    k_work_cancel_delayable(&window_work);
    k_work_cancel_delayable(&hold_work);
    k_work_cancel_sync(&start_work, &sync);
    k_work_cancel_sync(&finalize_work, &sync);
    atomic_set(&state, ST_IDLE);
    /* The keyword pipeline may be up, and whoever asked for the cancel wants the AKD1500 free. */
    kws_app_release();
    LOG_INF("fall alert: cancelled");
}

extern "C" bool fall_alert_is_active(void) {
    return atomic_get(&state) != ST_IDLE;
}

/* ---- shell ---- */

static int cmd_enable(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    enabled = argv[1][0] == '1';
    shell_print(sh, "voice check after a fall %s", enabled ? "on" : "off");
    return 0;
}

static int cmd_times(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    start_ms = (uint32_t)atoi(argv[1]);
    window_ms = (uint32_t)atoi(argv[2]);
    hold_ms = (uint32_t)atoi(argv[3]);
    shell_print(sh, "start %u ms, window %u ms, hold %u ms", (unsigned)start_ms,
                (unsigned)window_ms, (unsigned)hold_ms);
    return 0;
}

static int cmd_show(const struct shell* sh, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "enabled %d, state %ld, start %u ms, window %u ms, hold %u ms", enabled,
                (long)atomic_get(&state), (unsigned)start_ms, (unsigned)window_ms,
                (unsigned)hold_ms);
    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
    fall_alert_cmds, SHELL_CMD_ARG(enable, NULL, "enable 1|0", cmd_enable, 2, 0),
    SHELL_CMD_ARG(times, NULL, "times <start ms> <window ms> <hold ms>", cmd_times, 4, 0),
    SHELL_CMD(show, NULL, "Show the voice check settings", cmd_show), SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(fall_alert, &fall_alert_cmds, "Voice check after a fall", NULL);
