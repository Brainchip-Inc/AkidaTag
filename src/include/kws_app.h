#ifndef KWS_APP_H
#define KWS_APP_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Most edge learning classes a model may have: one bit each in the learned
 * class mask. */
#define KWS_EDGE_MAX_CLASSES 32

/* Program the model stored in LittleFS onto the AKD1500 and start the KWS
 * pipeline. Called once at boot, after storage, settings and BLE are up.
 *
 * Returns 0 on success, or -1 when no valid model is stored or it cannot be
 * programmed. The pipeline then starts with the first model installed over
 * BLE. */
int kws_app_init(void);

/* Start the KWS inference pipeline. Triggers the DMIC, resets smoothing /
 * DC-filter state, sets cur_kws_edge_state = STATE_INFERENCE, and notifies
 * kws_config so parameter setters will bounce the DMIC again. After
 * kws_app_release(), first programs the stored model onto the AKD1500 again.
 *
 * Idempotent: no-op if already running. Returns 0 on success, -ENOENT when no
 * model is stored, -EIO when it cannot be programmed, or the error from
 * starting the DMIC. */
int kws_app_start(void);

/* Stop the KWS inference pipeline. Halts the DMIC (drains the buffer queue),
 * notifies kws_config that the DMIC is off, and sets
 * cur_kws_edge_state = STATE_STOPPED. Keeps mfcc state alive so a subsequent
 * kws_app_start() is instantaneous.
 *
 * Idempotent: no-op if already stopped. Returns 0 on success. */
int kws_app_stop(void);

/* True when the pipeline is currently running. */
bool kws_app_is_running(void);

/* Stop keyword spotting and give up the AKD1500 so another use case can
 * program its own model: ends edge learning, keeping what was learned, stops
 * the pipeline, waits for inferences in flight and removes the asynchronous
 * completion thread and interrupt. The next kws_app_start() programs the
 * keyword model again. Returns true when the pipeline was running, after edge
 * learning ended. */
bool kws_app_release(void);

/* Install the keyword model just stored over BLE: program it, run one test
 * inference on the compiled sample, and start the pipeline when start_after is
 * true or this is the first keyword model since boot. The caller has called
 * kws_app_release(). Returns 0, -ENOENT when no model is stored, or -EIO when
 * it cannot be programmed or the test inference fails. */
int kws_app_install(bool start_after);

/* Start or stop keyword inference for the phone's deploy commands. While edge
 * learning is on, either one ends it first, keeping what was learned, then
 * leaves inference running or stopped as asked. Returns 0, or the error from
 * starting the DMIC. */
int kws_app_set_inference(bool run);

/* True when the model programmed on the AKD1500 supports edge learning, which
 * is when edge learning commands are accepted. False when no model is
 * programmed. */
bool kws_app_edge_learning_supported(void);

/* Edge learning mode, as the state report gives it. */
typedef enum {
    KWS_EDGE_OFF = 0,       /* edge learning off */
    KWS_EDGE_SELECTING = 1, /* on, choosing the class to learn */
    KWS_EDGE_LEARNING = 2,  /* learning the selected class */
} kws_edge_mode_t;

/* Keyword spotting state, as the phone mirrors it. */
typedef struct {
    bool inference_running;    /* keyword inference runs; never during edge learning */
    kws_edge_mode_t edge_mode; /* edge learning mode */
    uint8_t selected_class;    /* class the next learning session trains, 0 without classes */
    uint8_t class_count;       /* edge learning classes, 0 when the model cannot learn */
    uint32_t learned_classes;  /* bit i set when class i holds learned data */
} kws_app_state_t;

/* Fill state with the current keyword spotting state. Safe from any thread. */
void kws_app_get_state(kws_app_state_t* state);

#ifdef __cplusplus
}
#endif

#endif /* KWS_APP_H */
