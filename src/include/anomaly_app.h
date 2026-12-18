#ifndef ANOMALY_APP_H
#define ANOMALY_APP_H
/* Audio anomaly detection: 2 s microphone windows, embedded on the AKD1500 and scored against
 * the reference rows in the model's trailer. Each window goes to a connected phone as
 * command 17. */

#ifdef __cplusplus
extern "C" {
#endif

#define ANOMALY_APP_CLASS_COUNT 3
#define ANOMALY_APP_CLASS_LABELS "normal;anomaly;machine off"

/* 0, also when already running; -ENOENT when no anomaly model is stored; -EIO when it cannot be
 * programmed or its shape or trailer is wrong; or the microphone error. */
int anomaly_app_start(void);
/* Stops the microphone and restores its gain. Starts nothing else. */
void anomaly_app_stop(void);
/* Programs the anomaly model just stored and checks its trailer. Nothing runs afterwards. */
int anomaly_app_install(void);
/* Queues the command 18 reply: "18:<points>,<median windows>;\r", then the trailer's map as
 * "18:<hex>\r" frames of 11 points, 8 hex characters each. "18:0,0;\r" alone when no anomaly
 * model has been loaded since boot or its trailer has no map. */
void anomaly_app_send_map(void);

#ifdef __cplusplus
}
#endif
#endif
