/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */
#include <errno.h>
#include <soc.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <akd1500/akd1500_spi_driver.h>
#include <infra/system.h>
#include <stdio.h>
#include <stdlib.h>
#include <zephyr/device.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>
#include "akd_spi_flash.h"
#include "akd_spi_flash_handler.h"
#include "gpio/akd_wake_scope.h"
#include "io_objects.h"
#include "nrf_spi.h"

#ifdef __cplusplus
extern "C" {
#endif
#include "anomaly_app.h"
#include "motor_app.h"
#include "ble_services/ble_initialization.h"
#include "ble_services/file_transfer.h"
#include "boot_manager.h"
#include "error.h"
#include "fall_app.h"
#include "kws_app.h"
#include "kws_config.h"
#if IS_ENABLED(CONFIG_IMU_ENABLE_THREAD)
#include "imu_h/imu.h"
#endif
/* gpio.h guards its own AkidaTag-only contents and provides no-op inlines for the
 * rest (akd_wake_get / akd_wake_put / akd_wake_count), so it is included for
 * both boards. The AKD1500 shell commands below take wake references
 * unguarded. */
#include "gpio/gpio.h"
#ifdef CONFIG_AKIDATAG_BOARD
#include "battery/battery.h"
#include "ble_services/battery_service.h"
#include "button/user_button.h"
#include "current_ic/current_ic.h"
#endif
#include "led_init.h"
#include "littlefs_storage.h"
#if IS_ENABLED(CONFIG_CAMERA_ENABLE_THREAD)
#include "camera/spi_camera.h"
#endif
#if IS_ENABLED(CONFIG_WDT_ENABLE)
#include "watchdog_h/watchdog.h"
#endif
#ifdef __cplusplus
}
#endif

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

void cli_worker_proc_thread(void* a, void* b, void* c);

/* The shell's own AKD1500 wake reference: taken by the clock commands that need
 * the chip readable and parked awake afterwards, handed back by `akd_sleep 1`.
 * gpio.c counts holders and drives the SLEEP pin off that count (see
 * akd_wake_get). Only the shell thread touches this one, so taking and
 * returning it only has to be idempotent. */
static bool akd_dbg_wake_held;

/* Take the shell's wake reference, or do nothing if it already holds one. */
static void akd_dbg_wake_take(void) {
    if (!akd_dbg_wake_held) {
        akd_dbg_wake_held = true;
        akd_wake_get();
    }
}

#ifdef CONFIG_AKIDATAG_BOARD
/* Hand the shell's wake reference back, or do nothing if it holds none. Only
 * `akd_sleep`, an AkidaTag-only command, gives the reference back. */
static void akd_dbg_wake_release(void) {
    if (akd_dbg_wake_held) {
        akd_dbg_wake_held = false;
        akd_wake_put();
    }
}
#endif

/* Owns the boot wake reference that a successful gpio_init() leaves held, and
 * hands it back however main()'s boot sequence ends.
 *
 * Adopts rather than takes: gpio_init() has to start the count at 1 because it
 * is what configures akd_lp awake, so by the time main() can hold anything the
 * reference already exists.
 *
 * A single release statement is the wrong shape here: a destructor cannot be
 * bypassed by an early return added later, and an early return that skipped the
 * release once pinned the AKD1500 awake for the rest of the session.
 *
 * release() exists because main() also returns normally, long after the boot
 * sequence is over: the success path has to hand the reference back at the
 * moment the app goes idle, not when main() finally returns. Calling it twice,
 * or not at all, is safe. */
class AkdBootWakeScope {
   public:
    AkdBootWakeScope() = default;
    ~AkdBootWakeScope() {
        release();
    }
    void release(void) {
        if (held) {
            held = false;
            akd_wake_put();
        }
    }
    AkdBootWakeScope(const AkdBootWakeScope&) = delete;
    AkdBootWakeScope& operator=(const AkdBootWakeScope&) = delete;

   private:
    bool held = true;
};

#if IS_ENABLED(CONFIG_WDT_ENABLE)
/** Handle for the watchdog device  */
static const struct device* wdt;
static int wdt_channel_id;
#endif

#if IS_ENABLED(CONFIG_IMU_ENABLE_THREAD)
/* IMU thread variables*/
K_THREAD_STACK_DEFINE(imu_stack, IMU_STACK_SIZE);
struct k_thread imu_thread;
k_tid_t imu_tid;
#endif

#ifdef CONFIG_AKIDATAG_BOARD
/* CURRENT thread variables*/
K_THREAD_STACK_DEFINE(current_stack, CURRENT_STACK_SIZE);
struct k_thread current_thread;
k_tid_t current_tid;
#endif
const struct device* wdt_dev;  // Global watchdog device
void kick_watchdog(void) {
    if (wdt_dev) {
        // wdt_feed(wdt_dev, 0); // Feed the watchdog
        LOG_INF("Watchdog fed");
    }
}

/* helper function to swap the endianness */
uint32_t swap_endian(uint32_t value) {
    return ((value >> 24) & 0x000000FF) | ((value >> 8) & 0x0000FF00) |
           ((value << 8) & 0x00FF0000) | ((value << 24) & 0xFF000000);
}

// int spi_flash_erase_helper_func(uint32_t offset, uint32_t size);

extern "C" int64_t time_ms() {
    return k_uptime_get();
}

extern "C" void msleep(uint32_t duration) {
    k_sleep(K_MSEC(duration));
}

/* Ends in k_panic() rather than exit(): the libc exit() spins forever, which looks
 * like a hang until the watchdog fires, while the kernel fatal error path logs the
 * faulting thread and resets the board at once. */
void panic(const char* format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    k_panic();
    CODE_UNREACHABLE;
}

K_THREAD_STACK_DEFINE(cli_worker_stack, CONFIG_SHELL_STACK_SIZE);
K_THREAD_STACK_DEFINE(led_stack, LED_STACK_SIZE);

struct k_thread cli_worker_thread;

#if IS_ENABLED(CONFIG_CAMERA_ENABLE_THREAD)
struct k_thread camera_thread;
k_tid_t camera_thread_id;
K_THREAD_STACK_DEFINE(camera_stack, CAMERA_STACK_SIZE);
#endif
struct k_thread led_thread;
k_tid_t cli_worker_tid;
k_tid_t led_tid;
#define CLI_WORKER_PRIORITY 4

const struct device* uart;

void uart_init(void) {
    uart = DEVICE_DT_GET(DT_NODELABEL(uart0));
    if (!device_is_ready(uart)) {
        LOG_ERR("UART not ready");
    } else {
        LOG_INF("UART is ready");
    }
}

#if IS_ENABLED(CONFIG_CAMERA_ENABLE_THREAD)
static int initialize_spi_camera_interface(void) {
    camera_thread_id =
        k_thread_create(&camera_thread, camera_stack, CAMERA_STACK_SIZE, camera_capture_thread,
                        NULL, NULL, NULL, CAMERA_PRIORITY, K_USER,
                        K_FOREVER  // START SUSPENDED
        );

    k_thread_start(camera_thread_id);

    return 0;
}
#endif
#if IS_ENABLED(CONFIG_IMU_ENABLE_THREAD)
static int start_imu_proc(void) {
    imu_tid = k_thread_create(&imu_thread, imu_stack, IMU_STACK_SIZE, imu_data_thread, NULL, NULL,
                              NULL, IMU_PRIORITY, K_USER,
                              K_FOREVER  // START SUSPENDED
    );

    k_thread_start(imu_tid);
    return 0;
}
#endif
void check_reset_reason(void) {
    uint32_t cause = 0;

    if (hwinfo_get_reset_cause(&cause) != 0) {
        LOG_ERR("Failed to read reset cause");
        return;
    }

    LOG_INF("Reset cause: 0x%08x", cause);

    if (cause & RESET_LOW_POWER_WAKE) {
        LOG_INF("Wakeup from System OFF");
    }
    if (cause & RESET_PIN) {
        LOG_INF("Reset from RESET pin");
    }
    if (cause & RESET_WATCHDOG) {
        LOG_INF("Reset from Watchdog");
    }
    if (cause & RESET_SOFTWARE) {
        LOG_INF("Reset from software reset");
    }

    /* Do not clear here — init_boot_count() reads and clears later */
}
#ifdef CONFIG_AKIDATAG_BOARD
/**
 * @brief Log the hardware revision the image was built for and the SoC device ID.
 *
 * The device ID is the one the phone app shows as Device ID once connected, so a
 * console can be matched to the board the app is connected to.
 */
static void log_board_identity(void) {
    uint8_t id[8];
    char id_hex[2 * sizeof(id) + 1] = "unknown";
    ssize_t length = hwinfo_get_device_id(id, sizeof(id));

    if (length == (ssize_t)sizeof(id)) {
        bin2hex(id, sizeof(id), id_hex, sizeof(id_hex));
    }
    LOG_INF("AkidaTag hardware revision %s, device ID %s", CONFIG_BOARD_REVISION, id_hex);
}
#endif
/**
 * @brief Create and start the LED indication thread.
 *
 * This function creates the LED indication thread with the configured
 * stack size and priority.
 *
 * @return 0 on successful thread creation and start.
 */
static int start_led_ind(void) {
    led_tid = k_thread_create(&led_thread, led_stack, LED_STACK_SIZE, led_ind_thread, NULL, NULL,
                              NULL, LED_PRIORITY, K_USER,
                              K_FOREVER  // START SUSPENDED
    );

    k_thread_start(led_tid);
    return 0;
}
#ifdef CONFIG_AKIDATAG_BOARD
static int start_current_proc(void) {
    current_tid =
        k_thread_create(&current_thread, current_stack, CURRENT_STACK_SIZE, current_data_thread,
                        NULL, NULL, NULL, CURRENT_PRIORITY, K_USER, K_FOREVER);

    k_thread_start(current_tid);
    return 0;
}
#endif
int main(void) {
    check_reset_reason();
    /* LOG_INF("App Core Version: %s", CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION); */
    /* Image IDs defined by MCUboot */
    print_image_version(FLASH_AREA_ID(image_0), "App Core");
#ifdef CONFIG_AKIDATAG_BOARD
    log_board_identity();
#endif

    /*print_image_version(FLASH_AREA_ID(image_1), "Net Core");*/
#if IS_ENABLED(CONFIG_WDT_ENABLE)
    watchdog_init(&wdt, &wdt_channel_id);
#endif

#ifdef CONFIG_AKIDATAG_BOARD
    int err_gpio = gpio_init();
    if (err_gpio) {
        printf("GPIO init failed (err %d)\n", err_gpio);
        return -1;
    }
    int err_button = user_button_init();
    if (err_button) {
        LOG_ERR("User button init failed");
    }
    akidatag_peripherals_power_enable();
    int ret = battery_init();
    if (ret) {
        printf("Battery init failed (err %d)\n", ret);
    }
#endif
    /* Declared after gpio_init() so a failure there, which leaves no reference
     * held, is not followed by a release. Declared outside the board guard
     * because on the DK the whole wake API is a no-op stub. */
    AkdBootWakeScope boot_wake;

    uart_init();
    start_led_ind();
    led_set_state(LED_STATE_NORMAL_APP);
    LOG_INF("AkidaTag Application");
    confirm_image_if_needed();
    init_setting_sub_system();
    kws_config_init();
    file_transfer_init();
    ble_init();

    init_akd_object();
    akida_spiflash_init();

    /* Get the SPI NOR flash device defined in the device tree (node label:
     * ext_flash) and verify that the driver has initialized successfully before
     * using it.
     */
    const struct device* spi_flash = DEVICE_DT_GET(DT_NODELABEL(ext_flash));

    if (!device_is_ready(spi_flash)) {
        LOG_ERR("SPI flash not ready");
    } else {
        LOG_INF("SPI flash device ready: %s", spi_flash->name);
    }
    int err = storage_init();
    if (err != 0) {
        LOG_ERR("LittleFS mount failed %d", err);
    } else {
        LOG_INF("LittleFS mount succeeded %d", err);
    }

    init_boot_count();
#ifdef CONFIG_AKIDATAG_BOARD
    /* Battery thread runs fuel_gauge_init in the background — boot continues. */
    battery_start();
    start_current_proc();
#endif

    cli_worker_tid =
        k_thread_create(&cli_worker_thread, cli_worker_stack, CONFIG_SHELL_STACK_SIZE,
                        cli_worker_proc_thread, NULL, NULL, NULL, CLI_WORKER_PRIORITY, K_USER,
                        K_FOREVER  // START SUSPENDED
        );
    k_thread_start(cli_worker_tid);
    /* Without a stored keyword model the board still serves fall detection and
     * model uploads. */
    kws_app_init();
    /* Hand back the boot wake reference gpio_init() left held: the model is
     * programmed and the app is now idle until the first utterance. Released here
     * rather than left to the destructor so the moment is unchanged - main()
     * returns much later, and the chip must be allowed to sleep as soon as boot
     * stops needing it. */
    boot_wake.release();
#if IS_ENABLED(CONFIG_IMU_ENABLE_THREAD)
    start_imu_proc();
#endif

#if IS_ENABLED(CONFIG_CAMERA_ENABLE_THREAD)
    initialize_spi_camera_interface();
#endif
    // ... inside a function like main() or a separate initialization function
    LOG_INF("Current CPU frequency: %u MHz", SystemCoreClock / 1000000);
    // You can also inspect the NRF_CLOCK_S->HFCLKCTRL register value
    LOG_INF("NRF_CLOCK_S->HFCLKCTRL: %d", NRF_CLOCK_S->HFCLKCTRL);

    return 0;
}

/* Whether keyword spotting ran when the current model transfer began. */
static bool kws_ran_before_transfer;

extern "C" void file_transfer_prepare_model(void) {
    fall_app_stop();
    anomaly_app_stop();
    motor_app_stop();
    kws_ran_before_transfer = kws_app_release();
}

/* Only one use case holds the AKD1500 at a time, so installing a model first
 * stops the others again, in case the phone started one during the transfer. */
extern "C" int file_transfer_install_model(int slot) {
    fall_app_stop();
    anomaly_app_stop();
    motor_app_stop();
    if (slot == MODEL_SLOT_MOTOR) {
        return motor_app_install();
    }
    if (slot == MODEL_SLOT_FALL) {
        return fall_app_install();
    }
    if (slot == MODEL_SLOT_ANOMALY) {
        return anomaly_app_install();
    }
    bool kws_ran = kws_app_release();
    return kws_app_install(kws_ran || kws_ran_before_transfer);
}

void cli_worker_proc_thread(void* a, void* b, void* c) {
    LOG_INF("CLI Worker: ");

    while (1) {
#if IS_ENABLED(CONFIG_WDT_ENABLE)
        if (all_threads_healthy()) {
            wdt_feed(wdt, wdt_channel_id);
        }
#endif
#ifdef CONFIG_AKIDATAG_BOARD
        if (is_ble_connected() && app_start_flag) {
            battery_service_send(CMD_STREAM_STS);
        }
#endif
        process_led();
        k_msleep(1000);
    }
}

/* shell cli function to set external host MCU/AKD1500 as SPI master. Not a
 * FlashClaim, whose release hands the flash back to the AKD1500: the routing
 * chosen here is meant to outlast the command. */
static int cmd_set(const struct shell* shell, size_t argc, char** argv) {
    if (argc != 2) {
        LOG_INF("Usage: set <bool>");
        return -EINVAL;
    }
    size_t value = strtoul(argv[1], NULL, 0);

    LOG_INF("Value = %d", value);
    if (value != 0 && value != 1) {
        LOG_INF("Invalid <bool> value %d", value);
        return -EINVAL;
    }
    k_mutex_lock(&akd_flash_mutex, K_FOREVER);
    akd_wake_get();
    akida_config_spi(value);
    if (value == 1) {
        spi_flash_read_id(spi_driver);
    }
    akd_wake_put();
    k_mutex_unlock(&akd_flash_mutex);

    return 0;
}

/* ===================================================================== */
/* AKD1500 high-freq SPI investigation helpers (exploration only).        */
/* ===================================================================== */

#define AKD_DEVICE_ID_REG 0xFCC00000U
/* akd1500.read() returns the native-uint32 word; the AKD1500 device ID, shown
 * MSB-first as bytes "09 03 A1 BC", reads back as the word 0xBCA10309. */
#define AKD_DEVICE_ID_VAL 0xBCA10309U
/* AKD1500 clock/reset controller (base 0xFCE0_1000) + Chip-Info (0xFCE0_0010) */
#define AKD_CHIP_INFO_REG 0xFCE00010U   /* [9:8]=OP_MODE, [13]=SEL_CLK */
#define AKD_CLK_GENCTRL_REG 0xFCE01000U /* [0]=PLLCLK_SEL [1]=SEL_MAN [4]=BYPASS */
#define AKD_CLK_PLLCTRL_REG 0xFCE01010U
#define AKD_CLK_PLLSTAT_REG 0xFCE01014U /* [0]=PLL_LOCK */
#define AKD_CLK_DIVUPD_REG 0xFCE0102CU  /* [0]=DIV_UPDATE_EN */
#define AKD_CLK_SYSDIV_REG 0xFCE01030U
#define AKD_CLK_SPISDIV_REG 0xFCE0103CU /* [7:0]=SPIS_DIV_RATIO (reset 2) */

static uint32_t akd_reg_rd(uint32_t addr) {
    uint32_t v = 0;
    akd1500.read(addr, &v, 4);
    return v;
}
static void akd_reg_wr(uint32_t addr, uint32_t val) {
    akd1500.write(addr, &val, 4);
}

/* Read one 32-bit AKD1500 register at the current SPI clock. */
static int cmd_akida_rd(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akida_rd <hexaddr>");
        return -EINVAL;
    }
    uint32_t addr = strtoul(argv[1], NULL, 0);
    AkdWakeScope akd_wake;
    shell_print(sh, "AKD[0x%08X] = 0x%08X", addr, akd_reg_rd(addr));
    return 0;
}

/* Write one 32-bit AKD1500 register, then read it back. */
static int cmd_akida_wr(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 3) {
        shell_print(sh, "Usage: akida_wr <hexaddr> <hexval>");
        return -EINVAL;
    }
    uint32_t addr = strtoul(argv[1], NULL, 0);
    uint32_t val = strtoul(argv[2], NULL, 0);
    AkdWakeScope akd_wake;
    akd_reg_wr(addr, val);
    shell_print(sh, "AKD[0x%08X] <= 0x%08X (readback 0x%08X)", addr, val, akd_reg_rd(addr));
    return 0;
}

#ifdef CONFIG_AKIDATAG_BOARD
/* akd_sleep <0|1>: take (0) or release (1) the SHELL'S OWN wake reference.
 *
 * It does not drive the SLEEP pin. The pin follows a reference count (see
 * akd_wake_get in gpio.h) and the shell is one holder among several, so `1`
 * gives the shell's reference back and the chip sleeps only once every other
 * holder — a KWS inference, a learning session, an in-progress flash access —
 * has given theirs back too. The command prints the remaining count so the
 * difference is visible. Both directions are idempotent, and the AKD1500 clock
 * commands take this same single reference, which is how they leave the chip
 * readable for follow-up probes.
 *
 * This is why the command no longer refuses while KWS is running: it cannot
 * fight the per-inference duty cycle any more, because it can only give back
 * what the shell itself took. */
static int cmd_akd_sleep(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akd_sleep <0|1>");
        return -EINVAL;
    }
    bool sleep = strtoul(argv[1], NULL, 0) != 0;
    if (sleep) {
        akd_dbg_wake_release();
    } else {
        akd_dbg_wake_take();
    }
    unsigned int refs = akd_wake_count();
    shell_print(sh, "shell wake reference %s; %u reference(s) held, AKD1500 %s",
                sleep ? "released" : "taken", refs, refs ? "awake" : "sleeping");
    return 0;
}
#endif

/* Drop to a safe 1.4 MHz clock and dump/decode the AKD1500 clock state. This
 * tells us whether the SPI_S core is on the fast PLL or the slow bypass clock
 * (the ¼-rule then sets the true max host SCK). Leaves the clock at 1.4 MHz. */
static int cmd_akd_clkinfo(const struct shell* sh, size_t argc, char** argv) {
    if (kws_app_is_running()) {
        kws_app_stop();
    }
    /* Hold the shell's wake reference: an asleep chip reads all-0 (misleading
     * decode), and the command leaves the chip readable for the follow-up probes
     * it recommends. `akd_sleep 1` gives the reference back. */
    akd_dbg_wake_take();
    uint32_t op_hz = akd_spi_get_frequency(); /* the operating host clock */
    akd_spi_set_frequency(1400000);
    (void)akd_reg_rd(AKD_DEVICE_ID_REG); /* flush the pointer-swap reconfigure */

    uint32_t devid = akd_reg_rd(AKD_DEVICE_ID_REG);
    uint32_t chip = akd_reg_rd(AKD_CHIP_INFO_REG);
    uint32_t gen = akd_reg_rd(AKD_CLK_GENCTRL_REG);
    uint32_t pllc = akd_reg_rd(AKD_CLK_PLLCTRL_REG);
    uint32_t plls = akd_reg_rd(AKD_CLK_PLLSTAT_REG);
    uint32_t divu = akd_reg_rd(AKD_CLK_DIVUPD_REG);
    uint32_t sysd = akd_reg_rd(AKD_CLK_SYSDIV_REG);
    uint32_t spisd = akd_reg_rd(AKD_CLK_SPISDIV_REG);

    uint32_t op_mode = (chip >> 8) & 0x3;
    uint32_t sel_clk = (chip >> 13) & 0x1;
    uint32_t pllclk_sel = gen & 0x1;
    uint32_t pllclk_sel_man = (gen >> 1) & 0x1;
    uint32_t pll_bypass = (gen >> 4) & 0x1;
    uint32_t pll_lock = plls & 0x1;
    uint32_t spis_div = spisd & 0xff;
    uint32_t sys_div = sysd & 0xff;
    uint32_t divf_val = (pllc & 0x1ff) + 1;
    uint32_t divr_val = ((pllc >> 16) & 0x3f) + 1;
    uint32_t divq_val = 1u << ((pllc >> 24) & 0x7);
    uint32_t pllout_mhz = (50u * divf_val) / (divr_val * divq_val);
    uint32_t vco_mhz = (50u * divf_val) / divr_val;
    uint32_t pllclk_mhz = pllclk_sel ? pllout_mhz : 25u;

    shell_print(sh, "--- AKD1500 clock state (operating host ~%u Hz; read @1.4 MHz) ---", op_hz);
    shell_print(sh, "DEVICE_ID   0x%08X (%s)", devid,
                devid == AKD_DEVICE_ID_VAL ? "OK" : "BAD-read");
    shell_print(sh, "CHIP_INFO   0x%08X : OP_MODE=%u (bit9=OP_MODE1=%s), SEL_CLK=%u", chip, op_mode,
                (op_mode & 0x2) ? "SAFE" : "normal", sel_clk);
    shell_print(sh, "GEN_CTRL    0x%08X : PLLCLK_SEL=%u PLLCLK_SEL_MAN=%u PLL_BYPASS=%u", gen,
                pllclk_sel, pllclk_sel_man, pll_bypass);
    shell_print(sh, "PLL_CTRL    0x%08X : DIVF=%u DIVR=%u DIVQ=%u => PLLOUT ~%u MHz (VCO ~%u MHz)",
                pllc, divf_val, divr_val, divq_val, pllout_mhz, vco_mhz);
    shell_print(sh, "PLL_STATUS  0x%08X : PLL_LOCK=%u", plls, pll_lock);
    shell_print(sh, "DIV_UPDATE  0x%08X   SYS_DIV 0x%08X (ratio=%u)   SPIS_DIV 0x%08X (ratio=%u)",
                divu, sysd, sys_div, spisd, spis_div);

    /* Infer the SPI_S core clock and the ¼-rule host ceiling, plus the core clock. */
    const char* src = pllclk_sel ? "PLL" : "REF(25MHz)";
    uint32_t spis_core_mhz = spis_div ? pllclk_mhz / spis_div : pllclk_mhz;
    uint32_t sys_core_mhz = sys_div ? pllclk_mhz / sys_div : pllclk_mhz;
    shell_print(sh, "=> SPI_S core src=%s div=%u => ~%u MHz => host SCK ceiling ~%u MHz", src,
                spis_div, spis_core_mhz, spis_core_mhz / 4);
    shell_print(sh, "=> core (SYS) src=%s div=%u => ~%u MHz", src, sys_div, sys_core_mhz);
    shell_print(sh, "(clock left at 1.4 MHz; use akd_pll_on then spi_freq/akd_probe)");
    return 0;
}

/* Manually switch the AKD1500 SPI_S core clock onto the 400 MHz PLL (needed in
 * Safe Mode, where the auto-switch is disabled). Runs entirely at 1.4 MHz. Per
 * AKD500 clkrst spec §9.1.2. Leaves the clock at 1.4 MHz. */
static int cmd_akd_pll_on(const struct shell* sh, size_t argc, char** argv) {
    if (kws_app_is_running()) {
        kws_app_stop();
    }
    AkdWakeScope akd_wake;
    akd_spi_set_frequency(1400000);
    (void)akd_reg_rd(AKD_DEVICE_ID_REG);

    uint32_t gen = akd_reg_rd(AKD_CLK_GENCTRL_REG);
    shell_print(sh, "before: GEN_CTRL=0x%08X PLL_LOCK=%u", gen,
                akd_reg_rd(AKD_CLK_PLLSTAT_REG) & 1);

    akd_core_clock_to_pll(); /* shared with the boot path */

    uint32_t genr = akd_reg_rd(AKD_CLK_GENCTRL_REG);
    uint32_t spisd = akd_reg_rd(AKD_CLK_SPISDIV_REG) & 0xff;
    uint32_t core = spisd ? 800 / spisd : 800;
    shell_print(
        sh, "after:  GEN_CTRL=0x%08X PLLCLK_SEL=%u SPIS_DIV=%u => core ~%u MHz => ceiling ~%u MHz",
        genr, genr & 1, spisd, core, core / 4);
    shell_print(sh, "(clock left at 1.4 MHz; now raise with spi_freq/akd_probe)");
    return 0;
}

/* Set the AKD1500 core clock (Hz). Refuse while KWS runs — it sleeps the chip
 * per-inference (clocks gated), so a change would race and not land; stop it
 * first (app stop). Wakes the chip so the write lands after a stop. */
static int cmd_akd_coreclk(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akd_coreclk <hz>");
        return -EINVAL;
    }
    if (kws_app_is_running()) {
        shell_print(sh, "KWS running — stop it first (app stop)");
        return -EBUSY;
    }
    uint32_t hz = strtoul(argv[1], NULL, 0);
    akd_dbg_wake_take();
    int rc = akd_core_clock_set(hz);
    if (rc) {
        shell_error(sh, "akd_coreclk %u failed (err %d)", hz, rc);
        return rc;
    }
    uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
    shell_print(sh, "core clock %u Hz; DEVICE_ID 0x%08X (%s)", hz, v,
                v == AKD_DEVICE_ID_VAL ? "OK" : "BAD-read");
    return 0;
}

/* Reprogram the AKD1500 PLL output (Hz), 600e6..800e6 in 12.5 MHz steps. Drops
 * host SPI during the switch, so refuse while KWS runs. Leaves host at 1.4 MHz. */
static int cmd_akd_pll(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akd_pll <hz>  (600e6..800e6, 12.5 MHz steps)");
        return -EINVAL;
    }
    if (kws_app_is_running()) {
        shell_print(sh, "KWS running — stop it first (app stop)");
        return -EBUSY;
    }
    uint32_t hz = strtoul(argv[1], NULL, 0);
    akd_dbg_wake_take();
    int rc = akd_pll_set(hz);
    if (rc) {
        shell_error(sh, "akd_pll %u failed (err %d)", hz, rc);
        return rc;
    }
    uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
    shell_print(sh, "PLL %u Hz; DEVICE_ID 0x%08X (%s) (host @1.4 MHz; raise with spi_freq)", hz, v,
                v == AKD_DEVICE_ID_VAL ? "OK" : "BAD-read");
    return 0;
}

/* Set the core (SYS) divider off the current PLLCLK: akd_sysdiv <n>. Refuse while
 * KWS runs (chip sleeps per-inference); wakes the chip so the write lands. */
static int cmd_akd_sysdiv(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akd_sysdiv <n>");
        return -EINVAL;
    }
    if (kws_app_is_running()) {
        shell_print(sh, "KWS running — stop it first (app stop)");
        return -EBUSY;
    }
    uint32_t n = strtoul(argv[1], NULL, 0);
    akd_dbg_wake_take();
    int rc = akd_sys_div_set(n);
    if (rc) {
        shell_error(sh, "akd_sysdiv %u rejected (err %d)", n, rc);
        return rc;
    }
    uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
    shell_print(sh, "SYS_DIV=%u; DEVICE_ID 0x%08X (%s)", n, v,
                v == AKD_DEVICE_ID_VAL ? "OK" : "BAD-read");
    return 0;
}

/* Run the AKD1500 from the 25 MHz reference (1) or back onto the PLL (0). Drops
 * host SPI, so refuse while KWS runs. Leaves host at 1.4 MHz. */
static int cmd_akd_clkref(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: akd_clkref <0|1>");
        return -EINVAL;
    }
    if (kws_app_is_running()) {
        shell_print(sh, "KWS running — stop it first (app stop)");
        return -EBUSY;
    }
    bool on = strtoul(argv[1], NULL, 0) != 0;
    akd_dbg_wake_take();
    int rc = akd_clk_use_ref(on);
    uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
    shell_print(sh, "AKD1500 clock: %s; DEVICE_ID 0x%08X (%s) (host @1.4 MHz)",
                on ? "25 MHz ref" : "PLL", v, v == AKD_DEVICE_ID_VAL ? "OK" : "BAD-read");
    return rc;
}

/* Read the device-ID <count> times at the CURRENT clock; report mismatches. */
static int cmd_akd_rdtest(const struct shell* sh, size_t argc, char** argv) {
    uint32_t count = (argc >= 2) ? strtoul(argv[1], NULL, 0) : 100;
    uint32_t bad = 0, sample = 0;
    AkdWakeScope akd_wake;
    uint32_t first = akd_reg_rd(AKD_DEVICE_ID_REG);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
        if (v != AKD_DEVICE_ID_VAL) {
            bad++;
            sample = v;
        }
    }
    shell_print(
        sh, "rdtest @%u Hz (FREQ.reg=0x%08X): %u reads, %u BAD, first=0x%08X sample=0x%08X => %s",
        akd_spi_get_frequency(), akd_spi_read_freq_reg(), count, bad, first, sample,
        bad == 0 ? "PASS" : "FAIL");
    return 0;
}

/* Self-contained sweep point: set freq, flush reconfigure, apply rx-delay,
 * then read device-ID <count> times. Usage: akd_probe <hz> <rxdelay> [count] */
static int cmd_akd_probe(const struct shell* sh, size_t argc, char** argv) {
    if (argc < 3) {
        shell_print(sh, "Usage: akd_probe <hz> <rxdelay 0-7> [count=200]");
        return -EINVAL;
    }
    uint32_t hz = strtoul(argv[1], NULL, 0);
    uint32_t rxd = strtoul(argv[2], NULL, 0);
    uint32_t count = (argc >= 4) ? strtoul(argv[3], NULL, 0) : 200;

    if (kws_app_is_running()) {
        kws_app_stop();
    }
    AkdWakeScope akd_wake;
    if (akd_spi_set_clock(hz) != 0) {
        shell_error(sh, "freq %u rejected", hz);
        return -EINVAL;
    }
    (void)akd_reg_rd(AKD_DEVICE_ID_REG); /* flush reconfigure (applies freq) */
    akd_spi_apply_rxdelay(rxd);          /* apply rx-delay after freq settles */

    uint32_t bad = 0, sample = 0, first = akd_reg_rd(AKD_DEVICE_ID_REG);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = akd_reg_rd(AKD_DEVICE_ID_REG);
        if (v != AKD_DEVICE_ID_VAL) {
            bad++;
            sample = v;
        }
    }
    shell_print(sh,
                "probe req=%u eff=%u FREQ.reg=0x%08X rxd=%u : %u reads %u BAD first=0x%08X "
                "sample=0x%08X => %s",
                hz, akd_spi_get_frequency(), akd_spi_read_freq_reg(), rxd, count, bad, first,
                sample, bad == 0 ? "PASS" : "FAIL");
    return 0;
}

/* Set IFTIMING.RXDELAY at runtime (apply after a spi_freq change). */
static int cmd_spi_rxdelay(const struct shell* sh, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(sh, "Usage: spi_rxdelay <0-7>");
        return -EINVAL;
    }
    akd_spi_apply_rxdelay(strtoul(argv[1], NULL, 0));
    return 0;
}

/* shell cli function to set the AKD1500 host SPI clock at runtime, for sweeping
 * rates (e.g. 8/16/32 MHz) to find the reliable maximum. Stops KWS to avoid
 * racing an in-flight transfer, then reads back the device ID at the new clock
 * as an integrity check. */
static int cmd_spi_freq(const struct shell* shell, size_t argc, char** argv) {
    if (argc != 2) {
        shell_print(shell, "Usage: spi_freq <hz>  (current: %u Hz)", akd_spi_get_frequency());
        return -EINVAL;
    }
    uint32_t hz = strtoul(argv[1], NULL, 0);

    bool was_running = kws_app_is_running();
    if (was_running) {
        kws_app_stop();
    }

    AkdWakeScope akd_wake;
    int rc = akd_spi_set_clock(hz);
    if (rc == 0) {
        /* Pure register read at the new clock; garbage/timeout here means the rate
         * is too high for the current SPIM instance / wiring. */
        get_akida_device_id(shell);
        shell_print(shell,
                    "SPI freq now %u Hz (SPIM4 FREQUENCY reg=0x%08X) - check the "
                    "device ID above is valid",
                    akd_spi_get_frequency(), akd_spi_read_freq_reg());
    } else {
        shell_error(shell, "spi_freq failed (err %d); still %u Hz", rc, akd_spi_get_frequency());
    }

    if (was_running) {
        kws_app_start();
    }
    return rc;
}

/* shell cli function to invoke erase function */
static int cmd_full_erase(const struct shell* shell, size_t argc, char** argv) {
    led_set_state(LED_STATE_FLASH_WRITE);
    if (spi_flash_erase_helper_func(0x1000, FLASH_MAX_16_MB_SIZE - 0x1000)) {
        return 1;
    }
    /* After success pattern, return to NORMAL */
    /* Restore correct runtime state */
    if (is_ble_connected()) {
        led_set_state(LED_STATE_BLE_CONNECTED);
    } else {
        led_set_state(LED_STATE_NORMAL_APP);
    }
    return 0;
}

/* The audio threads: capture from pdm_mic.c, processing from kws_app.cpp. */
extern k_tid_t capture_tid;
extern k_tid_t process_tid;

#if IS_ENABLED(CONFIG_WDT_ENABLE)
/**
 * @brief CLI command to stop all worker threads.
 *
 * This shell command aborts all active worker threads using
 * k_thread_abort(). The thread IDs are cleared after aborting.
 *
 * Once the worker threads are stopped:
 *  - Health flags will no longer be updated
 *  - all_threads_healthy() will return false
 *  - Watchdog feeding will stop
 *  - The system will reset after the watchdog timeout
 *
 * Usage:
 *   threads_stop
 *
 * @param shell Pointer to the Zephyr shell instance.
 * @param argc  Argument count (unused).
 * @param argv  Argument vector (unused).
 *
 * @return 0 Always returns 0.
 */
static int cmd_threads_stop(const struct shell* shell, size_t argc, char** argv) {
    bool any_thread_stopped = false;
    shell_print(shell, "Stopping all worker threads...");

    if (capture_tid) {
        k_thread_abort(capture_tid);
        capture_tid = NULL;
        any_thread_stopped = true;
    }

    if (process_tid) {
        k_thread_abort(process_tid);
        process_tid = NULL;
        any_thread_stopped = true;
    }

#if IS_ENABLED(CONFIG_IMU_ENABLE_THREAD)
    if (imu_tid) {
        k_thread_abort(imu_tid);
        imu_tid = NULL;
        any_thread_stopped = true;
    }
#endif

    if (!any_thread_stopped) {
        shell_print(shell, "No threads have been initialized.");
    } else {
        shell_print(shell, "Threads stopped successfully.");
    }

    return 0;
}

SHELL_CMD_REGISTER(threads_stop, NULL, "Stop all worker threads", cmd_threads_stop);
#endif

SHELL_CMD_REGISTER(full_erase, NULL, "Erase flash: erase <size>", cmd_full_erase);
SHELL_CMD_REGISTER(set, NULL, "Set MCU/AKD1500 as SPI-Master: set <bool> (0:AKD1500 1:MCU)",
                   cmd_set);
SHELL_CMD_REGISTER(spi_freq, NULL, "Set AKD1500 host SPI clock (Hz): spi_freq <hz>", cmd_spi_freq);

/* --- AKD1500 high-freq SPI investigation commands (exploration) --- */
SHELL_CMD_REGISTER(akida_rd, NULL, "Read AKD reg: akida_rd <hexaddr>", cmd_akida_rd);
SHELL_CMD_REGISTER(akida_wr, NULL, "Write AKD reg: akida_wr <hexaddr> <hexval>", cmd_akida_wr);
SHELL_CMD_REGISTER(akd_clkinfo, NULL, "Dump AKD1500 SPI_S core-clock/PLL state (@1.4 MHz)",
                   cmd_akd_clkinfo);
SHELL_CMD_REGISTER(akd_pll_on, NULL, "Switch AKD1500 SPI_S core clock onto the 400 MHz PLL",
                   cmd_akd_pll_on);
SHELL_CMD_REGISTER(akd_coreclk, NULL, "Set AKD1500 core clock (Hz): akd_coreclk <hz>",
                   cmd_akd_coreclk);
SHELL_CMD_REGISTER(akd_pll, NULL, "Reprogram AKD1500 PLL output (Hz): akd_pll <600e6..800e6>",
                   cmd_akd_pll);
SHELL_CMD_REGISTER(akd_sysdiv, NULL, "Set AKD1500 core (SYS) divider: akd_sysdiv <n>",
                   cmd_akd_sysdiv);
SHELL_CMD_REGISTER(akd_clkref, NULL, "AKD1500 clock source: akd_clkref <0=PLL|1=25MHz ref>",
                   cmd_akd_clkref);
SHELL_CMD_REGISTER(akd_rdtest, NULL, "Read device-ID N times at current clock: akd_rdtest <count>",
                   cmd_akd_rdtest);
SHELL_CMD_REGISTER(akd_probe, NULL, "Probe reads: akd_probe <hz> <rxdelay 0-7> [count]",
                   cmd_akd_probe);
SHELL_CMD_REGISTER(spi_rxdelay, NULL, "Set SPIM4 rx-delay: spi_rxdelay <0-7>", cmd_spi_rxdelay);
#ifdef CONFIG_AKIDATAG_BOARD
SHELL_CMD_REGISTER(akd_sleep, NULL,
                   "AKD1500 wake reference: akd_sleep <0|1> (0 = take, 1 = "
                   "release; the chip sleeps only when no holder is left)",
                   cmd_akd_sleep);
#endif
