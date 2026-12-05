#ifndef _IMU_H
#define _IMU_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>

/* IMU configuration limits
 * These macros define the valid encoding ranges for IMU configuration
 * parameters. The values correspond to the Kconfig encoding.
 */
#define IMU_ODR_MIN 0
#define IMU_ODR_MAX 8

#define IMU_ACC_FS_MIN 0
#define IMU_ACC_FS_MAX 3

#define IMU_GYRO_FS_MIN 0
#define IMU_GYRO_FS_MAX 3

/* ISM330 Registers */
#define ISM_WHOAMI 0x0F
#define ISM_CTRL1_XL 0x10
#define ISM_CTRL2_G 0x11
#define ISM_CTRL3_C 0x12
#define ISM_OUTX_L_G 0x22
#define ISM_OUTX_L_XL 0x28
#define ISM_WHOAMI_EXPECTED 0x6B

#define SAMPLE_DELAY_MS 50

/* FIFO Configuration - OPTIMIZED */
#define FIFO_WATERMARK 8  // Very low for fastest interrupts!
#define MAX_SAMPLES_PER_READ 128
#define SAFETY_LIMIT 128  // Lower limit

/* FIFO Register Definitions */
#define ISM_FIFO_CTRL1 0x07
#define ISM_FIFO_CTRL2 0x08
#define ISM_FIFO_CTRL3 0x09
#define ISM_FIFO_CTRL4 0x0A
#define ISM_FIFO_STATUS1 0x3A
#define ISM_FIFO_STATUS2 0x3B
#define ISM_FIFO_DATA_OUT_TAG 0x78
#define ISM_FIFO_DATA_OUT_L 0x79
#define ISM_INT1_CTRL 0x0D

/* time out timeout */
#define INTERRUPT_TIMEOUT_MS 150

/* Accelerometer control registers*/
/* ODR_XL [7:4] */
typedef enum {
    ISM_XL_ODR_OFF = 0x0,
    ISM_XL_ODR_12HZ5 = 0x1,
    ISM_XL_ODR_26HZ = 0x2,
    ISM_XL_ODR_52HZ = 0x3,
    ISM_XL_ODR_104HZ = 0x4,
    ISM_XL_ODR_208HZ = 0x5,
    ISM_XL_ODR_416HZ = 0x6,
    ISM_XL_ODR_833HZ = 0x7,
    ISM_XL_ODR_1660HZ = 0x8,
    ISM_XL_ODR_3330HZ = 0x9,
    ISM_XL_ODR_6660HZ = 0xA,
} ism_xl_odr_t;

/* FS_XL [3:2] */
typedef enum {
    ISM_XL_FS_2G = 0x0,
    ISM_XL_FS_16G = 0x1,
    ISM_XL_FS_4G = 0x2,
    ISM_XL_FS_8G = 0x3,
} ism_xl_fs_t;

/*disable / enable LPF2*/
#define ISM_XL_LPF2_DISABLE 0x0
#define ISM_XL_LPF2_ENABLE 0x1

/*gyroscope control registers*/
/* ODR_G [7:4] */
typedef enum {
    ISM_G_ODR_OFF = 0x0,
    ISM_G_ODR_12HZ5 = 0x1,
    ISM_G_ODR_26HZ = 0x2,
    ISM_G_ODR_52HZ = 0x3,
    ISM_G_ODR_104HZ = 0x4,
    ISM_G_ODR_208HZ = 0x5,
    ISM_G_ODR_416HZ = 0x6,
    ISM_G_ODR_833HZ = 0x7,
    ISM_G_ODR_1660HZ = 0x8,
    ISM_G_ODR_3330HZ = 0x9,
    ISM_G_ODR_6660HZ = 0xA,
} ism_g_odr_t;

typedef enum {
    IMU_ACQ_STOP = 0,
    IMU_ACQ_START = 1,
} ism_start_stop;

/* FS_G [3:2] */
typedef enum {
    ISM_G_FS_250DPS = 0x0,
    ISM_G_FS_500DPS = 0x1,
    ISM_G_FS_1000DPS = 0x2,
    ISM_G_FS_2000DPS = 0x3,
} ism_g_fs_t;

/* FS_125 [1] */
#define ISM_G_FS_125_DISABLE 0
#define ISM_G_FS_125_ENABLE 1

/* FS_125 [1] */
#define ISM_G_FS_4000_DISABLE 0
#define ISM_G_FS_4000_ENABLE 1

/* To reset the register */
#define REG_RESET (0x00)

#define IMU_STACK_SIZE 4096
#define IMU_PRIORITY 1 /* highest */

#define ISM_CTRL3_BOOT (1U << 7)      /* BOOT */
#define ISM_CTRL3_BDU (1U << 6)       /* Block Data Update */
#define ISM_CTRL3_H_LACTIVE (1U << 5) /* Interrupt active level */
#define ISM_CTRL3_PP_OD (1U << 4)     /* Push-pull / Open-drain */
#define ISM_CTRL3_SIM_3WIRE (1U << 3) /* SPI 3-wire mode */
#define ISM_CTRL3_IF_INC (1U << 2)    /* Register auto-increment */
#define ISM_CTRL3_SW_RESET (1U << 0)  /* Software reset */

/* INT1_CTRL bit definitions */
#define ISM_INT1_DEN_DRDY_FLAG (1 << 7)
#define ISM_INT1_CNT_BDR (1 << 6)
#define ISM_INT1_FIFO_FULL (1 << 5)
#define ISM_INT1_FIFO_OVR (1 << 4)
#define ISM_INT1_FIFO_TH (1 << 3)
#define ISM_INT1_BOOT (1 << 2)
#define ISM_INT1_DRDY_G (1 << 1)
#define ISM_INT1_DRDY_XL (1 << 0)

/* FIFO mode selection (FIFO_MODE[2:0]) */
#define ISM_FIFO_MODE_BYPASS 0x00               /* 000: FIFO disabled */
#define ISM_FIFO_MODE_FIFO 0x01                 /* 001: FIFO mode (stop when full) */
#define ISM_FIFO_MODE_RESERVED_010 0x02         /* 010: Reserved */
#define ISM_FIFO_MODE_CONTINUOUS_TO_FIFO 0x03   /* 011: Continuous → FIFO */
#define ISM_FIFO_MODE_BYPASS_TO_CONTINUOUS 0x04 /* 100: Bypass → Continuous */
#define ISM_FIFO_MODE_RESERVED_101 0x05         /* 101: Reserved */
#define ISM_FIFO_MODE_CONTINUOUS 0x06           /* 110: Continuous (overwrite old) */
#define ISM_FIFO_MODE_BYPASS_TO_FIFO 0x07       /* 111: Bypass → FIFO */

/* FIFO Batch Data Rate codes */
#define ISM_BDR_NOT_BATCHED 0x00
#define ISM_BDR_12_5_HZ 0x01
#define ISM_BDR_26_HZ 0x02
#define ISM_BDR_52_HZ 0x03
#define ISM_BDR_104_HZ 0x04
#define ISM_BDR_208_HZ 0x05
#define ISM_BDR_417_HZ 0x06
#define ISM_BDR_833_HZ 0x07
#define ISM_BDR_1667_HZ 0x08
#define ISM_BDR_3333_HZ 0x09
#define ISM_BDR_6667_HZ 0x0A

/*tag ID*/
#define ACCELEROMETER 0x02
#define GYROSCOPE 0x01

#define MG_PER_G 1000.0f
#define MDPS_PER_DPS 1000.0f

/*data size*/
#define RAW_DATA_POLL_SIZE 6
#define RAW_DATA_INTR_SIZE 7
#define REG_BUF_SIZE 2
#define SEN_DATA_COUNT 3

/* ISM330 data structure */
struct ism330_data {
    int16_t accel[3];
    int16_t gyro[3];
};

/** IMU sample in physical units, with the calibration offsets removed. */
struct imu_sample {
    float acc[SEN_DATA_COUNT];  /**< acceleration in g */
    float gyro[SEN_DATA_COUNT]; /**< angular rate in dps */
};

/** Receives each sample of a stream, on the IMU thread. */
typedef void (*imu_sample_cb_t)(const struct imu_sample* sample);

/** Spacing of the fixed time grid a stream delivers samples on (200 Hz). */
#define IMU_STREAM_PERIOD_MS 5

/* Public APIs */
int32_t imu_init();
void imu_data_thread(void* a, void* b, void* c);

/**
 * @brief Configure both sensors and wait for the new settings to settle.
 *
 * @param odr      Output data rate code for both sensors, ism_xl_odr_t encoding.
 * @param acc_fs   Accelerometer full scale, ism_xl_fs_t.
 * @param gyro_fs  Gyroscope full scale, ism_g_fs_t.
 * @return 0, -ENODEV before the IMU thread has found the sensor, -EINVAL for
 *         codes out of range, or -EIO when the sensor does not answer.
 */
int imu_configure(uint8_t odr, uint8_t acc_fs, uint8_t gyro_fs);

/**
 * @brief Measure the sensor offsets while the device lies still and flat, with
 *        its Z axis up.
 *
 * Averages about 2.5 s of raw samples at the configured settings, which must use
 * the +-8 g accelerometer range. The offsets make the reading at rest 0, 0, +1 g
 * and no rotation, and stay valid while the ranges are unchanged. They last
 * until the next calibration or a reboot; a failed calibration clears them.
 *
 * @return 0, -EBUSY while a stream runs, -EINVAL at another accelerometer range,
 *         -EIO when the sensor does not answer, or -EAGAIN when the device moved
 *         or did not lie flat with its Z axis up.
 */
int imu_calibrate(void);

/**
 * @brief Tell whether the last calibration succeeded.
 */
bool imu_is_calibrated(void);

/**
 * @brief Deliver calibrated samples to @p cb on a fixed IMU_STREAM_PERIOD_MS
 *        grid until imu_stream_stop().
 *
 * Polls the configured sensor and resamples the timestamped readings onto the
 * grid with a cubic spline, so scheduling jitter does not reach @p cb.
 *
 * @param cb  Receives each sample on the IMU thread; must return quickly.
 * @return 0, or -ENOTSUP when the IMU is built for FIFO interrupt mode.
 */
int imu_stream_start(imu_sample_cb_t cb);

/**
 * @brief Stop the stream and power the sensors down. Calibration is kept.
 *
 * A sample being delivered as this is called can still reach the callback.
 */
void imu_stream_stop(void);

#endif /* ACC_GYRO_H_ */