#ifndef FALL_ALERT_H
#define FALL_ALERT_H
/* The voice check after a fall.
 *
 * A detected fall is held, not reported at once. The board swaps to the keyword model, listens for
 * a short window, and sends the phone ONE message: "fall+<keyword>" when help, sos or emergency
 * was said, "fall" when nothing was. Then it swaps back to the fall model and detects again.
 *
 * The fall model and the keyword model never run together: only one model sits on the AKD1500. The
 * swaps take seconds, so they run on the flow's own work queue, never on the thread that detected
 * the fall. Without a stored keyword model, or without a phone to tell, a fall is reported at once
 * as it always was. */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief A fall was detected, on the fall inference thread. Must not block.
 *
 * @param confidence_pct  Smoothed fall probability, percent.
 * @return true when the flow now owns the event and the caller must not report it, false when the
 *         caller reports it the plain way.
 */
bool fall_alert_on_fall(float confidence_pct);

/**
 * @brief A keyword was detected by keyword spotting, on its inference thread.
 *
 * @return true when an alert is waiting on a keyword, in which case the caller must not send the
 *         keyword to the phone itself; false when the keyword is an ordinary one.
 */
bool fall_alert_on_keyword(const char* label, float confidence_pct);

/**
 * @brief Abandon an alert that is open, sending nothing, and give the AKD1500 up. Waits for the
 *        flow's swap in progress. Nothing happens when no alert is open.
 *
 * Fall detection's own stop calls this; the flow itself pauses and resumes detection with
 * fall_app_pause() and fall_app_resume(), which do not.
 */
void fall_alert_cancel(void);

/** @brief Tell whether an alert is open: held, swapping, listening or finishing. */
bool fall_alert_is_active(void);

#ifdef __cplusplus
}
#endif

#endif /* FALL_ALERT_H */
