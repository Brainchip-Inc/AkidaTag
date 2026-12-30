#ifndef EDGE_LEARNING_H_
#define EDGE_LEARNING_H_
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/types.h>
/**
 * @brief Acknowledgement code sent when edge learning is started & completed.
 */
#define ACK_LEARNING_START 0xA6
#define ACK_LEARNING_DONE 0xA7

/**
 * @brief Hand a user input to the edge learning state machine.
 *
 * Shared by the BLE command characteristic and the `app el` shell command.
 * Rejected, with a log line, when the loaded model cannot learn, except that
 * 0 still ends edge learning when it is on.
 *
 * While fall detection runs, a 0 does not go to the state machine: it swaps to the
 * keyword model, which is the only one that can learn, and opens class selection.
 * When edge learning ends, keyword spotting is released and fall detection starts
 * again (see fall_swap_* in kws_app.cpp).
 *
 * @param value Input code: 0 toggles edge learning, which also works while the
 *              application is stopped and resumes inference on exit only if
 *              it was running; 1 starts learning, 2 resets every learned
 *              class, 3 selects the next class.
 */
void edge_learning_cmd_process(uint8_t value);

/**
 * @brief Notify that edge learning has started & completed.
 */
void learning_completed(void);
void learning_started(void);
#endif /* EDGE_LEARNING_H_ */