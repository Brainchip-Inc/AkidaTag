/* Keyword spotting state over the Nordic UART Service, command CMD_KWS_STATE:
 * the state report the phone mirrors, and the edge learning class labels. */

#include "ble_services/kws_state_service.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "ble_services/ble_frame.h"
#include "ble_services/ble_initialization.h"
#include "kws_app.h"
#include "kws_edge_labels.h"

LOG_MODULE_REGISTER(kws_state_service, CONFIG_LOG_DEFAULT_LEVEL);

#define FRAME_SINGLE 0
#define FRAME_MF_START 1
#define FRAME_MF_MID 2
#define FRAME_MF_LAST 3
#define FRAME_BUFFER_SIZE 128
#define DATA_PART_SIZE 96

/* Reports run on a thread of their own: one longer than the stack's
 * notification buffers waits for them to be freed, which cannot happen while
 * it blocks the Bluetooth receive thread or the system workqueue. Its priority
 * is below the audio threads, so a report never delays keyword spotting. */
#define REPORT_STACK_SIZE 2048
#define REPORT_PRIORITY K_PRIO_PREEMPT(8)

static K_THREAD_STACK_DEFINE(report_stack, REPORT_STACK_SIZE);
static struct k_work_q report_queue;

static const char* const label_errors[] = {
    [KWS_LABEL_ERR_STATE] = "STATE", [KWS_LABEL_ERR_INDEX] = "INDEX", [KWS_LABEL_ERR_LEN] = "LEN",
    [KWS_LABEL_ERR_CHARS] = "CHARS", [KWS_LABEL_ERR_FS] = "FS",
};

/** Send one CMD_KWS_STATE frame carrying data. Returns 0 or the send error. */
static int send_state_frame(int frame_type, uint32_t index, const char* data) {
    char data_part[DATA_PART_SIZE];
    char frame[FRAME_BUFFER_SIZE];
    int data_len = snprintf(data_part, sizeof(data_part), "%d:%s\r", CMD_KWS_STATE, data);
    snprintf(frame, sizeof(frame), "%d,%u,%d,%s", frame_type, index, data_len, data_part);
    return send_frame(frame);
}

/** Send the current state: one frame for the summary, then one per class.
 *  Stops at the first frame that cannot be sent, as when no phone listens. */
static void send_state_report(struct k_work* work) {
    ARG_UNUSED(work);

    kws_app_state_t state;
    kws_app_get_state(&state);

    char data[DATA_PART_SIZE];
    snprintf(data, sizeof(data), "%d,%d,%d,%d,", state.inference_running ? 1 : 0, state.edge_mode,
             state.selected_class, state.class_count);
    int err = send_state_frame(state.class_count ? FRAME_MF_START : FRAME_SINGLE, 0, data);
    for (uint32_t i = 0; err == 0 && i < state.class_count; i++) {
        char label[KWS_EDGE_LABEL_SIZE];
        kws_edge_label_get(i, label);
        snprintf(data, sizeof(data), "%u,%u,%s,", i, (state.learned_classes >> i) & 1u, label);
        err = send_state_frame(i + 1 == state.class_count ? FRAME_MF_LAST : FRAME_MF_MID, i + 1,
                               data);
    }
}

static K_WORK_DEFINE(report_work, send_state_report);

void kws_state_service_init(void) {
    const struct k_work_queue_config config = {.name = "kws_state_report"};

    k_work_queue_start(&report_queue, report_stack, K_THREAD_STACK_SIZEOF(report_stack),
                       REPORT_PRIORITY, &config);
}

void kws_state_report(void) {
    k_work_submit_to_queue(&report_queue, &report_work);
}

/** Set a label from "<index>:<text>", answer, and report the change. */
static void handle_label_request(const char* request) {
    char* end;
    unsigned long index = strtoul(request, &end, 10);
    if (!isdigit((unsigned char)request[0]) || *end != ':') {
        LOG_ERR("malformed label request \"%s\"", request);
        return;
    }
    const char* text = end + 1;
    size_t len = strlen(text);
    if (len > 0 && text[len - 1] == '\r') {
        len--;
    }

    kws_label_err_t err = KWS_LABEL_ERR_STATE;
    if (kws_app_edge_learning_supported()) {
        err = kws_edge_label_set(index, text, len);
    }

    char reply[DATA_PART_SIZE];
    if (err == KWS_LABEL_OK) {
        snprintf(reply, sizeof(reply), "LABEL:%lu:OK", index);
    } else {
        snprintf(reply, sizeof(reply), "LABEL:%lu:ERR:%s", index, label_errors[err]);
    }
    send_state_frame(FRAME_SINGLE, 0, reply);
    if (err == KWS_LABEL_OK) {
        kws_state_report();
    }
}

void kws_state_handle_command(const char* payload) {
    if (payload == NULL) {
        LOG_ERR("CMD_KWS_STATE with empty payload");
    } else if (strncmp(payload, "GET", 3) == 0) {
        kws_state_report();
    } else if (strncmp(payload, "LABEL:", 6) == 0) {
        handle_label_request(payload + 6);
    } else {
        LOG_ERR("unknown CMD_KWS_STATE request \"%s\"", payload);
    }
}
