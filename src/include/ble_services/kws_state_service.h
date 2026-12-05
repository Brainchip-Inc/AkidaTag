#ifndef KWS_STATE_SERVICE_H
#define KWS_STATE_SERVICE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the thread that sends the keyword spotting state reports.
 *
 * Call once while bringing up Bluetooth. Reports requested earlier are not
 * sent.
 */
void kws_state_service_init(void);

/**
 * @brief Ask for a keyword spotting state report to the phone.
 *
 * Safe from any thread. Requests made before the report goes out give one
 * report with the latest state. Nothing is sent while no phone is connected.
 */
void kws_state_report(void);

/**
 * @brief Handle a CMD_KWS_STATE request from the phone.
 *
 * @param payload Request after "<cmd>:": "GET" for a state report, or
 *                "LABEL:<index>:<text>" to set a class label, which is
 *                answered with "LABEL:<index>:OK" or
 *                "LABEL:<index>:ERR:<reason>".
 */
void kws_state_handle_command(const char* payload);

#ifdef __cplusplus
}
#endif

#endif /* KWS_STATE_SERVICE_H */
