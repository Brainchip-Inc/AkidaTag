#ifndef KWS_APP_H
#define KWS_APP_H

#include <stdbool.h>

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
 * kws_config so parameter setters will bounce the DMIC again.
 *
 * Idempotent: no-op if already running. Safe to call only *after*
 * start_dmic_audio_proc() has run once at boot (which configures the DMIC
 * and creates the capture / process threads). Returns 0 on success. */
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

/* Start or stop keyword inference for the phone's deploy commands. While edge
 * learning is on, starting ends edge learning and resumes inference, and
 * stopping keeps edge learning on and leaves inference off when it ends.
 * Returns 0, or the error from starting the DMIC. */
int kws_app_set_inference(bool run);

/* True when the model programmed on the AKD1500 supports edge learning, which
 * is when edge learning commands are accepted. False when no model is
 * programmed. */
bool kws_app_edge_learning_supported(void);

#ifdef __cplusplus
}
#endif

#endif /* KWS_APP_H */
