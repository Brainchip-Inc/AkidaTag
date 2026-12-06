#include "led/led_init.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
LOG_MODULE_REGISTER(led, LOG_LEVEL_DBG);

#ifdef CONFIG_DK_BOARD
#define RUN_STATUS_LED DK_LED1
#endif

/* A white LED and an RGB LED, as on AkidaTag revision 2, rather than a red and a green LED. */
#define LED_WHITE_AND_RGB (DT_NODE_EXISTS(WHITE_LED_NODE) && DT_NODE_EXISTS(BLUE_LED_NODE))

/* Ticks per half period of the white LED's advertising blink, about 0.5 s on and 0.5 s off. */
#define ADVERTISING_BLINK_TICKS 4

/* Ticks per half period of a fast blink, about 0.25 s on and 0.25 s off. */
#define FAST_BLINK_TICKS 2

/* One flash of the update success pattern lasts this long on and as long off. */
#define SUCCESS_FLASH_MS 300

/* The update success pattern flashes this many times. */
#define SUCCESS_FLASH_COUNT 3

/*
 * Global semaphore used to synchronize the LED indication thread with
 * dmic_capture_thread
 */
K_SEM_DEFINE(led_sem, 0, 1);

/* GPIO specs */
static const struct gpio_dt_spec red_led = GPIO_DT_SPEC_GET(RED_LED_NODE, gpios);

static const struct gpio_dt_spec green_led = GPIO_DT_SPEC_GET(GREEN_LED_NODE, gpios);

#if LED_WHITE_AND_RGB
static const struct gpio_dt_spec blue_led = GPIO_DT_SPEC_GET(BLUE_LED_NODE, gpios);

static const struct gpio_dt_spec white_led = GPIO_DT_SPEC_GET(WHITE_LED_NODE, gpios);
#endif

static const struct gpio_dt_spec* const all_leds[] = {
    &red_led,
    &green_led,
#if LED_WHITE_AND_RGB
    &blue_led,
    &white_led,
#endif
};

static atomic_t current_state = ATOMIC_INIT(LED_STATE_NORMAL_APP);

/* Uptime in milliseconds, truncated to 32 bits, at which current_state was last set. */
static atomic_t state_set_ms = ATOMIC_INIT(0);

static atomic_t ble_connected = ATOMIC_INIT(0);

static atomic_t ble_advertising = ATOMIC_INIT(0);

/* A bit per led_inference_t use case that is running inference. */
static atomic_t inference_running = ATOMIC_INIT(0);

#ifdef CONFIG_DK_BOARD
static int blink_status = 0;
#endif
/**
 * @brief Update BLE connection status.
 *
 * This function is expected to be called from the BLE
 * connection callback to inform the LED module about
 * current BLE connection state.
 *
 * @param connected true if BLE is connected, false otherwise.
 */
void ble_connection_callback(bool connected) {
    atomic_set(&ble_connected, connected ? 1 : 0);
}
/**
 * @brief Get current BLE connection status.
 *
 * @return true if BLE is connected.
 * @return false if BLE is disconnected.
 */
bool is_ble_connected(void) {
    return atomic_get(&ble_connected);
}

void led_set_advertising(bool advertising) {
    atomic_set(&ble_advertising, advertising ? 1 : 0);
}

void led_set_inference(led_inference_t use_case, bool running) {
    if (running) {
        atomic_or(&inference_running, use_case);
    } else {
        atomic_and(&inference_running, ~(atomic_val_t)use_case);
    }
}

int32_t led_init(void) {
    for (size_t i = 0; i < ARRAY_SIZE(all_leds); i++) {
        const struct gpio_dt_spec* led = all_leds[i];

        if (!gpio_is_ready_dt(led)) {
            LOG_ERR(" LED GPIO not ready (port=%s, pin=%d)", led->port->name, led->pin);
            return -ENODEV;
        }
        int ret = gpio_pin_configure_dt(led, GPIO_OUTPUT_INACTIVE);
        if (ret < 0) {
            LOG_ERR("   Configuration failed (err=%d)", ret);
            return ret;
        }
    }

    LOG_INF("   INITIALIZATION SUCCESS");

    return 0;
}

#if LED_WHITE_AND_RGB
/**
 * @brief Return true during the on half of a blink.
 *
 * @param tick Current LED tick.
 * @param half_period_ticks Ticks the LED stays on, and then off.
 */
static bool blink_on(uint32_t tick, uint32_t half_period_ticks) {
    return (tick / half_period_ticks) % 2 == 0;
}

/**
 * @brief Return how long ago, in milliseconds, the current state was set.
 */
static uint32_t ms_in_state(void) {
    return k_uptime_get_32() - (uint32_t)atomic_get(&state_set_ms);
}

/**
 * @brief Replace a timed state with the runtime state for the BLE link.
 *
 * Does nothing if another state has been set in the meantime.
 *
 * @param expected The timed state that has run its course.
 */
static void end_timed_state(led_state_t expected) {
    atomic_cas(&current_state, expected,
               is_ble_connected() ? LED_STATE_BLE_CONNECTED : LED_STATE_NORMAL_APP);
}

/**
 * @brief Light the RGB LED with any mix of its red, green and blue channels.
 */
static void show_rgb(bool red, bool green, bool blue) {
    gpio_pin_set_dt(&red_led, red);
    gpio_pin_set_dt(&green_led, green);
    gpio_pin_set_dt(&blue_led, blue);
}

/**
 * @brief Show the BLE link on the white LED.
 *
 * Solid while connected, blinking while advertising, and off while neither.
 *
 * @param tick Current LED tick.
 */
static void show_ble_link(uint32_t tick) {
    bool on = is_ble_connected() ||
              (atomic_get(&ble_advertising) && blink_on(tick, ADVERTISING_BLINK_TICKS));

    gpio_pin_set_dt(&white_led, on);
}

/**
 * @brief Show the LED state on the RGB LED.
 *
 * - NORMAL_APP, BLE_CONNECTED : Yellow while a use case reports inference, otherwise off
 * - MODEL_RECEIVING           : Blue fast blink
 * - FLASH_WRITE               : Blue
 * - UPDATE_SUCCESS            : Green flashes 3 times, then the runtime state
 * - UPDATE_FAILED             : Red fast blink
 * - LEARN_SPEAK_NOW           : Red, prompting the user to speak
 * - DETECTED                  : Green for LED_DETECTED_HOLD_MS while a use case reports
 *                               inference, then the runtime state
 *
 * @param state Current LED state.
 * @param tick Current LED tick.
 */
static void show_state_on_rgb(led_state_t state, uint32_t tick) {
    switch (state) {
        case LED_STATE_MODEL_RECEIVING:
            show_rgb(false, false, blink_on(tick, FAST_BLINK_TICKS));
            break;

        case LED_STATE_FLASH_WRITE:
            show_rgb(false, false, true);
            break;

        case LED_STATE_UPDATE_SUCCESS: {
            uint32_t elapsed = ms_in_state();

            if (elapsed < 2 * SUCCESS_FLASH_COUNT * SUCCESS_FLASH_MS) {
                show_rgb(false, (elapsed / SUCCESS_FLASH_MS) % 2 == 0, false);
            } else {
                end_timed_state(LED_STATE_UPDATE_SUCCESS);
            }
            break;
        }

        case LED_STATE_UPDATE_FAILED:
            show_rgb(blink_on(tick, FAST_BLINK_TICKS), false, false);
            break;

        case LED_STATE_LEARN_SPEAK_NOW:
            show_rgb(true, false, false);
            break;

        case LED_STATE_DETECTED:
            if (atomic_get(&inference_running) != 0 && ms_in_state() < LED_DETECTED_HOLD_MS) {
                show_rgb(false, true, false);
            } else {
                end_timed_state(LED_STATE_DETECTED);
            }
            break;

        default: {
            bool inferring = atomic_get(&inference_running) != 0;

            show_rgb(inferring, inferring, false);
            break;
        }
    }
}

#else
/**
 * @brief Turn ON the RED LED.
 *
 * Sets the red LED GPIO to active state.
 *
 * @return 0 on success, negative error code on failure.
 */
static int red_led_on(void) {
    return gpio_pin_set_dt(&red_led, LED_ON);
}
/**
 * @brief Turn OFF the RED LED.
 *
 * Sets the red LED GPIO to inactive state.
 *
 * @return 0 on success, negative error code on failure.
 */
static int red_led_off(void) {
    return gpio_pin_set_dt(&red_led, LED_OFF);
}
/**
 * @brief Turn ON the GREEN LED.
 *
 * Sets the green LED GPIO to active state.
 *
 * @return 0 on success, negative error code on failure.
 */
static int green_led_on(void) {
    return gpio_pin_set_dt(&green_led, LED_ON);
}
/**
 * @brief Turn OFF the GREEN LED.
 *
 * Sets the green LED GPIO to inactive state.
 *
 * @return 0 on success, negative error code on failure.
 */
static int green_led_off(void) {
    return gpio_pin_set_dt(&green_led, LED_OFF);
}
/**
 * @brief Show the LED state on the red and green LEDs.
 *
 * - NORMAL_APP         : Green slow blink (2s), Red OFF
 * - BLE_CONNECTED      : Green ON, Red OFF
 * - MODEL_RECEIVING    : Green ON, Red fast blink (500ms)
 * - FLASH FULL_ERASE   : Green ON, Red ON
 * - UPDATE_SUCCESS     : Both LEDs blink 3 times, then
 *                        restore runtime state based on BLE status
 * - UPDATE_FAILED      : Green OFF, Red ON
 * - LEARN_SPEAK_NOW    : Red ON (prompt to speak); green follows BLE status
 * - DETECTED           : Red ~500ms flash, then restore runtime state
 *                        based on BLE status
 *
 * @param state Current LED state.
 * @param tick Current LED tick.
 */
static void show_state_on_red_green(led_state_t state, uint32_t tick) {
    switch (state) {
        case LED_STATE_NORMAL_APP:
            /* LED1: Slow blink (2s), LED2: OFF */
            if ((tick / 10) % 2 == 0)
                green_led_on();
            else
                green_led_off();

            red_led_off();
            break;

        case LED_STATE_BLE_CONNECTED:
            /* LED1: ON, LED2: OFF */
            green_led_on();
            red_led_off();
            break;

        case LED_STATE_MODEL_RECEIVING:
            /* LED1: ON, LED2: Fast blink (500ms) */
            green_led_on();
            if ((tick / 2) % 2 == 0)
                red_led_on();
            else
                red_led_off();
            break;

        case LED_STATE_FLASH_WRITE:
            /* LED1: ON, LED2: ON */
            green_led_on();
            red_led_on();
            break;

        case LED_STATE_UPDATE_SUCCESS: {
            /* Blink both LEDs 3× (300ms ON/OFF) */
            uint32_t local_tick = 0;

            while (local_tick < 18) {  // 300ms ON + 300ms OFF = 6 ticks
                if ((local_tick / 3) % 2 == 0) {
                    green_led_on();
                    red_led_on();
                } else {
                    green_led_off();
                    red_led_off();
                }

                k_msleep(LED_TICK_MS);
                local_tick++;
            }

            green_led_off();
            red_led_off();

            /* After success pattern, return to NORMAL */
            /* Restore correct runtime state */
            if (is_ble_connected()) {
                atomic_set(&current_state, LED_STATE_BLE_CONNECTED);
            } else {
                atomic_set(&current_state, LED_STATE_NORMAL_APP);
            }
            break;
        }

        case LED_STATE_UPDATE_FAILED:
            /* LED1: OFF, LED2: ON */
            green_led_off();
            red_led_on();
            break;

        case LED_STATE_LEARN_SPEAK_NOW:
            /* Red ON for the full speak window; green follows BLE status */
            if (is_ble_connected()) {
                green_led_on();
            } else if ((tick / 10) % 2 == 0) {
                green_led_on();
            } else {
                green_led_off();
            }
            red_led_on();
            break;

        case LED_STATE_DETECTED: {
            /* Single ~500ms red flash; preserve green's behavior */
            bool ble = is_ble_connected();
            if (ble) {
                green_led_on();
            }
            red_led_on();
            k_msleep(500);
            red_led_off();
            atomic_set(&current_state, ble ? LED_STATE_BLE_CONNECTED : LED_STATE_NORMAL_APP);
            break;
        }

        default:
            break;
    }
}
#endif

/**
 * @brief LED indication thread.
 *
 * This thread continuously monitors the current LED state
 * and updates LED patterns accordingly. A board with a white
 * and an RGB LED shows the BLE link on the white LED and the
 * state on the RGB LED; any other board shows the state on its
 * red and green LEDs.
 *
 * Synchronization:
 * The thread waits for a signal from DMIC thread using a semaphore.
 * If the semaphore is given (k_sem_give), the LED thread wakes immediately
 * and updates the LED state. If no signal is received within LED_TICK_MS,
 * the wait call times out and the LED thread continues execution using the
 * timeout as a fallback timing mechanism.
 *
 * This allows the LED logic to operate in two modes:
 * 1) Synchronized with DMIC thread (when a signal is provided)
 * 2) Independently using a periodic timeout if that thread is not running
 *
 * @param a Unused
 * @param b Unused
 * @param c Unused
 */

void led_ind_thread(void* a, void* b, void* c) {
    if (led_init() < 0) {
        LOG_ERR("LED init failed");
        return;
    }

    uint32_t tick = 0;

    while (1) {
        /* Wait for a signal from DMIC thread to update the LED state. */
        k_sem_take(&led_sem, K_MSEC(LED_TICK_MS));

        led_state_t state = atomic_get(&current_state);

#if LED_WHITE_AND_RGB
        show_ble_link(tick);
        show_state_on_rgb(state, tick);
#else
        show_state_on_red_green(state, tick);
#endif

        tick++;
    }
}
/**
 * @brief Set LED indication state.
 *
 * Updates the current LED state in a thread-safe manner.
 * The LED indication thread will reflect the new state
 * on next scheduling cycle.
 *
 * @param state New LED state to apply.
 */
void led_set_state(led_state_t state) {
    atomic_set(&state_set_ms, (atomic_val_t)k_uptime_get_32());
    atomic_set(&current_state, state);
}
/**
 * @brief Toggle the run status LED to indicate system is alive
 *
 * Pure LED toggle — no sleep. The caller is responsible for pacing
 * (e.g. a k_msleep in the worker loop). On AkidaTag this is a no-op since
 * there is no dedicated run status LED.
 */
void process_led(void) {
#ifdef CONFIG_DK_BOARD
    dk_set_led(RUN_STATUS_LED, (++blink_status) % 2);
#endif
}
