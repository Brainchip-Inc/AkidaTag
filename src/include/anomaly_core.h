#ifndef ANOMALY_CORE_H
#define ANOMALY_CORE_H
/* Anomaly front end, scorer and result frame. Plain C, so tests/host builds it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ANOMALY_FRAMES 62
#define ANOMALY_BANDS 40
#define ANOMALY_ROWS 64 /* the 62 frames, then two rows of band levels */
#define ANOMALY_EMBEDDING_LENGTH 128
#define ANOMALY_WINDOW_SAMPLES 32000
#define ANOMALY_MAX_NEIGHBOURS 8
#define ANOMALY_MAX_MEDIAN_WINDOWS 32

/* The trailer's fixed part, read as stored: 44 bytes, little-endian. */
typedef struct {
    float frame_scale_low, frame_scale_high, level_scale_low, level_scale_high;
    float level_rows_min_hz, pump_gate_low_hz, pump_gate_high_hz, pump_gate_level, threshold;
    uint16_t neighbour_count, median_window_count, embedding_length, reference_count;
} anomaly_parameters_t;

typedef struct {
    float log_mel_frames[ANOMALY_FRAMES][ANOMALY_BANDS];
    int16_t frame_samples[640];
    uint16_t frame_fill, frame_count, window_fill;
} anomaly_window_t;

/* Reuse: the pump in STATE_PUMP_OFF, the pump_gate_* names and the frame's P is this demo's
 * machine. Rename them for an idle machine of any kind before a second machine type ships: the
 * letter is on the wire, so the phone app changes with it. */
typedef enum { STATE_NOT_SCORING, STATE_PUMP_OFF, STATE_NORMAL, STATE_ANOMALY } anomaly_state_t;

typedef struct {
    anomaly_parameters_t parameters;
    const int8_t* reference_rows;
    float* reference_row_lengths;
    float recent_scores[ANOMALY_MAX_MEDIAN_WINDOWS];
    uint16_t recent_score_count, next_score_index;
    float median_score, window_score; /* of the last scored window */
    uint16_t nearest_rows[ANOMALY_MAX_NEIGHBOURS];
} anomaly_detector_t;

/* 0, or -ENOMEM. Call before the first window. */
int anomaly_front_end_init(void);
/* True when a window ended; its model input and pump gate statistic are then filled. */
bool anomaly_window_push(anomaly_window_t* window, const anomaly_parameters_t* parameters,
                         const int16_t* samples, size_t sample_count,
                         uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS], float* pump_gate_out);
int anomaly_pump_gate_band_count(const anomaly_parameters_t* parameters);
/* 0, or -EINVAL when a reference row is all zeros. */
int anomaly_detector_init(anomaly_detector_t* detector, const anomaly_parameters_t* parameters,
                          const int8_t* rows, float* row_lengths);
bool anomaly_gate_is_open(const anomaly_detector_t* detector, float pump_gate_statistic);
/* The state of a window. embedding is NULL when the gate was closed or the inference failed. */
anomaly_state_t anomaly_detector_decide(anomaly_detector_t* detector, float pump_gate_statistic,
                                        const float* embedding);
/* The command 17 data part's length, or -1 when out is too small. */
int anomaly_format_result(const anomaly_detector_t* detector, anomaly_state_t state, char* out,
                          size_t out_size);

#ifdef __cplusplus
}
#endif
#endif
