#include "imu_h/imu_motor.h"

#include <math.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include "imu_h/imu.h"

LOG_MODULE_REGISTER(imu_motor, LOG_LEVEL_INF);

/* ================= MOTOR MONITORING CAPTURE =================
 *
 *   - accelerometer samples go into a ring buffer, numbered from 0;
 *   - every gyro sample is a spline knot at that position;
 *   - a window starting at sample s is complete once sample s+255 has arrived
 *     and a few gyro knots after the window have arrived, so the spline is
 *     fitted to data on both sides of it. Its gyro axes are then the cubic
 *     spline of the knots around the window, evaluated at every accelerometer
 *     sample (see motor_features.h).
 */

#define MOTOR_ACC_ODR ISM_XL_ODR_416HZ
#define MOTOR_GYRO_ODR ISM_G_ODR_12HZ5
#define MOTOR_ACC_FS ISM_XL_FS_2G
#define MOTOR_GYRO_FS ISM_G_FS_250DPS
#define MOTOR_FIFO_ACC_BDR ISM_BDR_417_HZ
#define MOTOR_FIFO_GYRO_BDR ISM_BDR_12_5_HZ

/* mg per count at +-2 g, and mdps per count at +-250 dps (ISM330 datasheet). */
#define MOTOR_ACC_SENS_MG 0.061f
#define MOTOR_GYRO_SENS_MDPS 8.75f

/* The FIFO is read this often. About 4 words arrive every 10 ms. */
#define MOTOR_POLL_MS 10
/* Words read per poll at most, so one poll never holds the bus for long. */
#define MOTOR_MAX_WORDS_PER_POLL 64

#define MOTOR_RING_LEN 512 /* accelerometer ring, power of two, > window + lookahead */
#define MOTOR_KNOT_CAP 32  /* newest gyro samples kept, ~2.6 s at 12.5 Hz */
#define MOTOR_KNOTS_BEFORE 5
#define MOTOR_KNOTS_AFTER 5
#define MOTOR_WINDOW_HOP MOTOR_WIN_LEN /* non-overlapping, as evaluated */

#define MOTOR_THREAD_STACK 4096
#define MOTOR_THREAD_PRIORITY 5

#define I2C_NODE DT_NODELABEL(mysensor)
static const struct i2c_dt_spec dev_i2c = I2C_DT_SPEC_GET(I2C_NODE);

static atomic_t capture_active;
static motor_window_cb_t window_cb;
static motor_vib_cb_t vib_cb;

static K_THREAD_STACK_DEFINE(capture_stack, MOTOR_THREAD_STACK);
static struct k_thread capture_thread;
static k_tid_t capture_tid;

static float acc_now[3];
static float gyro_now[3];

static float ring[MOTOR_RING_LEN][3];
static uint32_t acc_n;      /* accelerometer samples received since the stream started */
static uint32_t next_start; /* position of the first sample of the next window */
static bool have_start;
static uint32_t knot_pos[MOTOR_KNOT_CAP];
static float knot_val[MOTOR_KNOT_CAP][3];
static int knot_n;
static float win[MOTOR_AXES][MOTOR_WIN_LEN];

static struct imu_motor_stats stats;

/* ---- live vibration preview ------------------------------------------------
 * A one-channel picture of the real vibration for the phone and the web page.
 * Gravity and slow tilt are taken out with a ~1 Hz high-pass, the axis that
 * vibrates most is followed (with hysteresis so it does not flicker between
 * axes), and the signal is reduced to MOTOR_VIB_RATE_HZ by keeping the largest
 * excursion of every MOTOR_VIB_DECIM samples, so peaks are not averaged away.
 * Output is in milli-g, delivered MOTOR_VIB_FRAME samples at a time. */
#define MOTOR_VIB_DECIM 4
#define MOTOR_VIB_DC_ALPHA (1.0f / 64.0f)
#define MOTOR_VIB_VAR_ALPHA (1.0f / 256.0f)
#define MOTOR_VIB_SWITCH_RATIO 1.5f

static float vib_dc[3];
static float vib_var[3];
static int vib_axis;
static bool vib_primed;
static float vib_peak;
static int vib_bin;
static int16_t vib_frame[MOTOR_VIB_FRAME];
static int vib_fill;

static void vib_reset(void) {
    vib_primed = false;
    vib_axis = 0;
    vib_peak = 0.0f;
    vib_bin = 0;
    vib_fill = 0;
}

static void vib_feed(const float a[3]) {
    motor_vib_cb_t cb = vib_cb;
    if (cb == NULL) {
        return;
    }
    if (!vib_primed) {
        for (int i = 0; i < 3; i++) {
            vib_dc[i] = a[i];
            vib_var[i] = 0.0f;
        }
        vib_primed = true;
    }
    float h[3];
    for (int i = 0; i < 3; i++) {
        vib_dc[i] += (a[i] - vib_dc[i]) * MOTOR_VIB_DC_ALPHA;
        h[i] = a[i] - vib_dc[i];
        vib_var[i] += (h[i] * h[i] - vib_var[i]) * MOTOR_VIB_VAR_ALPHA;
    }
    for (int i = 0; i < 3; i++) {
        if (vib_var[i] > vib_var[vib_axis] * MOTOR_VIB_SWITCH_RATIO) {
            vib_axis = i;
        }
    }
    float v = h[vib_axis];
    if (fabsf(v) >= fabsf(vib_peak)) {
        vib_peak = v;
    }
    if (++vib_bin < MOTOR_VIB_DECIM) {
        return;
    }
    vib_bin = 0;
    float mg = vib_peak * 1000.0f;
    vib_peak = 0.0f;
    if (mg > 32000.0f) {
        mg = 32000.0f;
    } else if (mg < -32000.0f) {
        mg = -32000.0f;
    }
    vib_frame[vib_fill++] = (int16_t)mg;
    if (vib_fill >= MOTOR_VIB_FRAME) {
        vib_fill = 0;
        cb(vib_frame, MOTOR_VIB_FRAME);
    }
}

/* ---- window assembly ---- */

static void stream_clear(void) {
    vib_reset();
    acc_n = 0;
    next_start = 0;
    have_start = false;
    knot_n = 0;
}

/** Forget the stream: windows must never span a gap in the samples. */
static void stream_reset(void) {
    stream_clear();
    stats.stream_resets++;
}

static void push_acc(void) {
    float* dst = ring[acc_n & (MOTOR_RING_LEN - 1)];
    dst[0] = acc_now[0];
    dst[1] = acc_now[1];
    dst[2] = acc_now[2];
    vib_feed(acc_now);
    acc_n++;
}

static void push_gyro(void) {
    if (knot_n == MOTOR_KNOT_CAP) {
        memmove(&knot_pos[0], &knot_pos[1], (MOTOR_KNOT_CAP - 1) * sizeof(knot_pos[0]));
        memmove(&knot_val[0], &knot_val[1], (MOTOR_KNOT_CAP - 1) * sizeof(knot_val[0]));
        knot_n--;
    }
    knot_pos[knot_n] = acc_n;
    knot_val[knot_n][0] = gyro_now[0];
    knot_val[knot_n][1] = gyro_now[1];
    knot_val[knot_n][2] = gyro_now[2];
    knot_n++;

    /* The first window starts once there are knots on both sides of it. */
    if (!have_start && knot_n >= MOTOR_KNOTS_BEFORE) {
        next_start = knot_pos[MOTOR_KNOTS_BEFORE - 1];
        have_start = true;
    }
}

/** Deliver every window that is complete. */
static void try_emit(void) {
    static float kx[MOTOR_MAX_KNOTS];
    static float ky[MOTOR_MAX_KNOTS][3];

    while (atomic_get(&capture_active) && have_start && window_cb != NULL) {
        uint32_t s = next_start;
        uint32_t e = s + MOTOR_WIN_LEN; /* one past the last sample */

        if ((int32_t)(acc_n - e) < 0) {
            return; /* accelerometer samples not all here yet */
        }
        if (acc_n - s > MOTOR_RING_LEN) {
            /* Fell behind by more than the ring holds. */
            LOG_WRN("motor: window start overwritten, restarting stream");
            stats.windows_skipped++;
            stream_reset();
            return;
        }

        /* Knots: the last few at or before s, and a few after e. */
        int first_after = -1; /* first knot at or after e */
        int last_before = -1; /* last knot at or before s */
        for (int j = 0; j < knot_n; j++) {
            if ((int32_t)(knot_pos[j] - s) <= 0) {
                last_before = j;
            }
            if (first_after < 0 && (int32_t)(knot_pos[j] - e) >= 0) {
                first_after = j;
            }
        }
        if (first_after < 0 || first_after + MOTOR_KNOTS_AFTER > knot_n - 1) {
            return; /* not enough gyro knots after the window yet */
        }
        if (last_before < 0) {
            /* No knot at or before the window start: the knots were pruned, or the
             * window opened ahead of them. Skip it. */
            stats.windows_skipped++;
            next_start += MOTOR_WINDOW_HOP;
            continue;
        }
        int j0 = last_before - (MOTOR_KNOTS_BEFORE - 1);
        if (j0 < 0) {
            j0 = 0;
        }
        int j1 = first_after + MOTOR_KNOTS_AFTER; /* inclusive */
        int n = j1 - j0 + 1;
        if (n > MOTOR_MAX_KNOTS) {
            j0 = j1 - MOTOR_MAX_KNOTS + 1;
            n = MOTOR_MAX_KNOTS;
        }
        for (int j = 0; j < n; j++) {
            kx[j] = (float)(int32_t)(knot_pos[j0 + j] - s);
            ky[j][0] = knot_val[j0 + j][0];
            ky[j][1] = knot_val[j0 + j][1];
            ky[j][2] = knot_val[j0 + j][2];
        }

        if (motor_gyro_upsample(kx, (const float(*)[3])ky, n, MOTOR_WIN_LEN, &win[3]) != 0) {
            stats.windows_skipped++;
            next_start += MOTOR_WINDOW_HOP;
            continue;
        }
        for (int i = 0; i < MOTOR_WIN_LEN; i++) {
            const float* a = ring[(s + (uint32_t)i) & (MOTOR_RING_LEN - 1)];
            win[0][i] = a[0];
            win[1][i] = a[1];
            win[2][i] = a[2];
        }

        next_start += MOTOR_WINDOW_HOP;
        stats.windows++;
        window_cb(win);
    }
}

/* ---- sensor ---- */

static int write_reg(uint8_t reg, uint8_t value) {
    uint8_t buf[2] = {reg, value};

    return i2c_write_dt(&dev_i2c, buf, sizeof(buf)) ? -EIO : 0;
}

static void sensor_power_down(void) {
    write_reg(ISM_FIFO_CTRL4, REG_RESET);
    write_reg(ISM_INT1_CTRL, REG_RESET);
    write_reg(ISM_CTRL1_XL, REG_RESET);
    write_reg(ISM_CTRL2_G, REG_RESET);
}

/** Put the FIFO in bypass and back to continuous, which empties it. */
static int fifo_restart(void) {
    int rc = write_reg(ISM_FIFO_CTRL4, REG_RESET);
    if (rc == 0) {
        k_msleep(10);
        rc = write_reg(ISM_FIFO_CTRL4, ISM_FIFO_MODE_CONTINUOUS);
    }
    return rc;
}

/** Configure the accelerometer, gyroscope and FIFO for motor monitoring. */
static int sensor_configure(void) {
    uint8_t id;
    uint8_t reg = ISM_WHOAMI;

    if (!device_is_ready(dev_i2c.bus)) {
        return -ENODEV;
    }
    if (i2c_write_read_dt(&dev_i2c, &reg, 1, &id, 1) != 0 || id != ISM_WHOAMI_EXPECTED) {
        return -ENODEV;
    }

    /* The accelerometer keeps its second low-pass filter on, as it did when the
     * training data was collected. */
    int rc = write_reg(ISM_CTRL3_C, ISM_CTRL3_BDU | ISM_CTRL3_IF_INC);
    if (rc == 0) {
        rc = write_reg(ISM_CTRL1_XL, (MOTOR_ACC_ODR << 4) | (MOTOR_ACC_FS << 2) |
                                         (ISM_XL_LPF2_ENABLE << 1));
    }
    if (rc == 0) {
        rc = write_reg(ISM_CTRL2_G, (MOTOR_GYRO_ODR << 4) | (MOTOR_GYRO_FS << 2));
    }
    if (rc == 0) {
        rc = write_reg(ISM_FIFO_CTRL4, REG_RESET);
    }
    if (rc == 0) {
        k_msleep(10);
        rc = write_reg(ISM_FIFO_CTRL1, 0);
    }
    if (rc == 0) {
        rc = write_reg(ISM_FIFO_CTRL2, REG_RESET);
    }
    if (rc == 0) {
        rc = write_reg(ISM_FIFO_CTRL3, (MOTOR_FIFO_GYRO_BDR << 4) | MOTOR_FIFO_ACC_BDR);
    }
    if (rc == 0) {
        rc = write_reg(ISM_FIFO_CTRL4, ISM_FIFO_MODE_CONTINUOUS);
    }
    if (rc == 0) {
        rc = write_reg(ISM_INT1_CTRL, REG_RESET); /* polled, no interrupt */
    }
    if (rc == 0) {
        /* Let the new rate and range settle. */
        k_msleep(100);
        rc = fifo_restart();
    }
    return rc;
}

/** Read what the FIFO holds. */
static void fifo_read(void) {
    uint8_t s1, s2;
    uint8_t raw[RAW_DATA_INTR_SIZE];

    if (i2c_reg_read_byte_dt(&dev_i2c, ISM_FIFO_STATUS1, &s1) ||
        i2c_reg_read_byte_dt(&dev_i2c, ISM_FIFO_STATUS2, &s2)) {
        stats.read_errors++;
        return;
    }
    if (s2 & BIT(6)) {
        stats.fifo_overflows++;
        LOG_WRN("motor FIFO overflow #%u", stats.fifo_overflows);
        fifo_restart();
        /* Samples are lost across a reset, so a window must not span it. */
        stream_reset();
        return;
    }

    int level = ((s2 & 0x03) << 8) | s1;
    if (level > MOTOR_MAX_WORDS_PER_POLL) {
        level = MOTOR_MAX_WORDS_PER_POLL;
    }
    for (int i = 0; i < level && atomic_get(&capture_active); i++) {
        if (i2c_burst_read_dt(&dev_i2c, ISM_FIFO_DATA_OUT_TAG, raw, RAW_DATA_INTR_SIZE)) {
            stats.read_errors++;
            return;
        }
        const uint8_t tag_sensor = (raw[0] >> 3) & 0x1F;
        const int16_t x = (int16_t)((raw[2] << 8) | raw[1]);
        const int16_t y = (int16_t)((raw[4] << 8) | raw[3]);
        const int16_t z = (int16_t)((raw[6] << 8) | raw[5]);

        if (tag_sensor == ACCELEROMETER) {
            acc_now[0] = (x * MOTOR_ACC_SENS_MG) / MG_PER_G;
            acc_now[1] = (y * MOTOR_ACC_SENS_MG) / MG_PER_G;
            acc_now[2] = (z * MOTOR_ACC_SENS_MG) / MG_PER_G;
            push_acc();
        } else if (tag_sensor == GYROSCOPE) {
            gyro_now[0] = (x * MOTOR_GYRO_SENS_MDPS) / MDPS_PER_DPS;
            gyro_now[1] = (y * MOTOR_GYRO_SENS_MDPS) / MDPS_PER_DPS;
            gyro_now[2] = (z * MOTOR_GYRO_SENS_MDPS) / MDPS_PER_DPS;
            push_gyro();
        }
        try_emit();
    }
}

static void capture_thread_fn(void* a, void* b, void* c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    while (atomic_get(&capture_active)) {
        fifo_read();
        k_msleep(MOTOR_POLL_MS);
    }
}

/* ---- public API ---- */

void imu_register_motor_callback(motor_window_cb_t cb) {
    window_cb = cb;
}

void imu_register_motor_vib_callback(motor_vib_cb_t cb) {
    vib_cb = cb;
}

int imu_motor_capture_start(void) {
    if (atomic_get(&capture_active)) {
        return 0;
    }
    int rc = sensor_configure();
    if (rc != 0) {
        LOG_ERR("motor capture: sensor setup failed (%d)", rc);
        sensor_power_down();
        return rc == -ENODEV ? -ENODEV : -EIO;
    }
    memset(&stats, 0, sizeof(stats));
    stream_clear();
    atomic_set(&capture_active, 1);
    capture_tid = k_thread_create(&capture_thread, capture_stack, K_THREAD_STACK_SIZEOF(capture_stack),
                                  capture_thread_fn, NULL, NULL, NULL, MOTOR_THREAD_PRIORITY, 0,
                                  K_NO_WAIT);
    k_thread_name_set(capture_tid, "imu_motor");
    LOG_INF("motor capture started (416 Hz accelerometer, 12.5 Hz gyroscope, FIFO polled)");
    return 0;
}

void imu_motor_capture_stop(void) {
    if (!atomic_get(&capture_active)) {
        return;
    }
    atomic_clear(&capture_active);
    k_thread_join(&capture_thread, K_SECONDS(2));
    sensor_power_down();
    LOG_INF("motor capture stopped (%u windows, %u skipped, %u overflows)", stats.windows,
            stats.windows_skipped, stats.fifo_overflows);
}

bool imu_motor_capture_is_active(void) {
    return atomic_get(&capture_active) != 0;
}

void imu_motor_get_stats(struct imu_motor_stats* st) {
    *st = stats;
}
