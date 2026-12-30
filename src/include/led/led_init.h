#ifndef _LED_INIT_H
#define _LED_INIT_H

#include <stdio.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>

/* External declaration of the LED synchronization semaphore.*/
extern struct k_sem led_sem;

/**
 * @brief Stack size allocated for LED indication thread.
 */
#define LED_STACK_SIZE 512

/**
 * @brief Priority assigned to LED indication thread.
 */
#define LED_PRIORITY 7

/**
 * @brief LED control macros.
 */
#define LED_OFF 0
#define LED_ON 1

/**
 * @brief Device Tree node labels for LEDs.
 *
 * Every board has a red and a green LED. A board that also has a blue and a
 * white LED, such as AkidaTag revision 2, shows the BLE link on the white LED
 * and everything else on its RGB LED.
 */
#define RED_LED_NODE DT_NODELABEL(led_red)
#define GREEN_LED_NODE DT_NODELABEL(led_green)
#define BLUE_LED_NODE DT_NODELABEL(led_blue)
#define WHITE_LED_NODE DT_NODELABEL(led_white)

/**
 * @brief LED tick interval in milliseconds.
 *
 * Defines the periodic interval used for LED state updates
 * (e.g., blinking patterns).
 */
#define LED_TICK_MS 120

/**
 * @brief How long the RGB LED shows a detection, in milliseconds.
 */
#define LED_DETECTED_HOLD_MS 3000

/**
 * @brief LED indication states.
 *
 * Defines different system states represented through
 * LED patterns.
 */
typedef enum {
    LED_STATE_NORMAL_APP,      /**< Normal application running */
    LED_STATE_BLE_CONNECTED,   /**< BLE connected */
    LED_STATE_MODEL_RECEIVING, /**< Model/firmware receiving over BLE */
    LED_STATE_FLASH_WRITE,     /**< Flash write in progress */
    LED_STATE_UPDATE_SUCCESS,  /**< Update completed successfully */
    LED_STATE_UPDATE_FAILED,   /**< Update failed */
    LED_STATE_LEARN_SPEAK_NOW, /**< Learning: prompting user to speak (Red ON) */
    LED_STATE_DETECTED,        /**< Inference detected something, such as a keyword */
} led_state_t;

/**
 * @brief Use cases that report a running inference to the LED subsystem.
 *
 * Each use case sets and clears only its own bit, so one stopping never hides
 * another that runs.
 */
typedef enum {
    LED_INFERENCE_KWS = BIT(0),     /**< Keyword spotting */
    LED_INFERENCE_FALL = BIT(1),    /**< Fall detection */
    LED_INFERENCE_ANOMALY = BIT(2), /**< Anomaly detection */
    LED_INFERENCE_MOTOR = BIT(3),   /**< Motor monitoring */
} led_inference_t;

/**
 * @brief BLE connection state.
 */
typedef enum {
    BLE_NOT_CONNECTED = 0, /**< BLE not connected */
    BLE_CONNECTED = 1,     /**< BLE connected */
} ble_state;

/**
 * @brief Configure every LED GPIO the board has as an output, off.
 *
 * @return 0 on success, negative error code on failure.
 */
int32_t led_init(void);

/**
 * @brief Set current LED state.
 *
 * Updates internal state variable to reflect the system status.
 *
 * @param state New LED state to be applied.
 */
void led_set_state(led_state_t state);

/**
 * @brief LED indication thread entry function.
 *
 * Handles LED patterns based on the current system state.
 *
 * @param a Unused
 * @param b Unused
 * @param c Unused
 */
void led_ind_thread(void* a, void* b, void* c);

void process_led(void);

/* Get current BLE connection status. */
bool is_ble_connected(void);

/**
 * @brief Notify the LED subsystem of a BLE connection state change.
 *
 * @param connected BLE_CONNECTED or BLE_NOT_CONNECTED
 */
void ble_connection_callback(bool connected);

/**
 * @brief Notify the LED subsystem whether the board is advertising over BLE.
 *
 * A board with a white LED blinks it while advertising and keeps it on while
 * connected. Other boards ignore this.
 *
 * @param advertising true once advertising starts, false once it stops.
 */
void led_set_advertising(bool advertising);

/**
 * @brief Notify the LED subsystem whether a use case is running inference.
 *
 * A board with an RGB LED shows solid yellow while any use case runs inference
 * and no other state is showing, and shows LED_STATE_DETECTED as green only
 * then. A use case that runs before anyone starts it, as keyword spotting does
 * from boot, reports nothing until then. Other boards ignore this.
 *
 * @param use_case The use case reporting.
 * @param running true while it runs inference, false once it stops.
 */
void led_set_inference(led_inference_t use_case, bool running);

#endif /* _LED_INIT_H */
