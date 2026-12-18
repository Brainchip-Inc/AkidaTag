/* Anomaly front end, scorer and result frame. Compiled with -ffp-contract=off: the float
 * arithmetic and its order match the export. */
#include "anomaly_core.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "kiss_fftr.h"

#define FRAME_LENGTH 640
#define HOP_LENGTH 512
#define WEIGHTED_BINS 320 /* the Nyquist bin carries no weight */

static kiss_fftr_cfg fft_configuration;
static float fft_input[FRAME_LENGTH];
static kiss_fft_cpx fft_output[WEIGHTED_BINS + 1];
static float bin_mels[WEIGHTED_BINS], lowest_mel, mel_step;

static float hz_to_mel(float hz) {
    return 1127.0f * logf(1.0f + hz / 700.0f);
}

int anomaly_front_end_init(void) {
    if (fft_configuration == NULL) {
        fft_configuration = kiss_fftr_alloc(FRAME_LENGTH, 0, NULL, NULL);
        /* The band edges take a correctly rounded log, as the keyword MFCC's folded constants
         * do; logf can be one bit off. */
        lowest_mel = 1127.0f * (float)log((double)(1.0f + 20.0f / 700.0f));
        mel_step = (1127.0f * (float)log((double)(1.0f + 4000.0f / 700.0f)) - lowest_mel) /
                   (float)(ANOMALY_BANDS + 1);
        for (int bin = 0; bin < WEIGHTED_BINS; bin++) {
            bin_mels[bin] = hz_to_mel(25.0f * (float)bin);
        }
    }
    return fft_configuration != NULL ? 0 : -ENOMEM;
}

/* Hann window, real FFT, power, triangular mel bands, log.
 * Reuse: nothing here but the constants is about anomalies. Move it to its own file, taking the
 * frame length, band count and frequency range, when a second model needs a log-mel input. */
static void log_mel_frame(const int16_t* samples, float* log_mel_out) {
    for (int i = 0; i < FRAME_LENGTH; i++) {
        fft_input[i] =
            ((float)samples[i] / 32768.0f) *
            (0.5f - 0.5f * cosf(6.28318530717958647692f * (float)i / (float)FRAME_LENGTH));
    }
    kiss_fftr(fft_configuration, fft_input, fft_output);
    for (int band = 0; band < ANOMALY_BANDS; band++) {
        const float left = lowest_mel + (float)band * mel_step;
        const float centre = lowest_mel + (float)(band + 1) * mel_step;
        const float right = lowest_mel + (float)(band + 2) * mel_step;
        float energy = 0.0f;
        for (int bin = 0; bin < WEIGHTED_BINS && bin_mels[bin] < right; bin++) {
            const float mel = bin_mels[bin];
            if (mel > left) {
                const kiss_fft_cpx x = fft_output[bin];
                energy +=
                    (x.r * x.r + x.i * x.i) * (mel <= centre ? (mel - left) / (centre - left)
                                                             : (right - mel) / (right - centre));
            }
        }
        log_mel_out[band] = logf(energy + 1e-6f);
    }
}

static double band_centre_hz(int band) {
    const double lowest = 1127.0 * log1p(20.0 / 700.0);
    const double step = (1127.0 * log1p(4000.0 / 700.0) - lowest) / (double)(ANOMALY_BANDS + 1);
    return 700.0 * expm1(((double)(band + 1) * step + lowest) / 1127.0);
}

static bool band_in_machine_gate(const anomaly_parameters_t* p, int band) {
    return band_centre_hz(band) >= (double)p->machine_gate_low_hz &&
           band_centre_hz(band) <= (double)p->machine_gate_high_hz;
}

int anomaly_machine_gate_band_count(const anomaly_parameters_t* parameters) {
    int count = 0;
    for (int band = 0; band < ANOMALY_BANDS; band++) {
        count += band_in_machine_gate(parameters, band);
    }
    return count;
}

static uint8_t scale_to_byte(float value, float low, float high) {
    float scaled = (value - low) / (high - low);
    if (isnan(scaled)) {
        return 0;
    }
    scaled = scaled < 0.0f ? 0.0f : (scaled > 1.0f ? 1.0f : scaled);
    return (uint8_t)(scaled * 255.0f + 0.5f);
}

/* Each band's frames less its mean, then its mean as the two level rows, as bytes. */
static void finish_window(const anomaly_window_t* window, const anomaly_parameters_t* p,
                          uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS],
                          float* machine_gate_out) {
    float gate_sum = 0.0f;
    int gate_band_count = 0;
    for (int band = 0; band < ANOMALY_BANDS; band++) {
        float band_sum = 0.0f;
        for (int t = 0; t < ANOMALY_FRAMES; t++) {
            band_sum += window->log_mel_frames[t][band];
        }
        const float band_mean = band_sum / (float)ANOMALY_FRAMES;
        for (int t = 0; t < ANOMALY_FRAMES; t++) {
            model_input[t][band] = scale_to_byte(window->log_mel_frames[t][band] - band_mean,
                                                 p->frame_scale_low, p->frame_scale_high);
        }
        model_input[ANOMALY_FRAMES][band] = model_input[ANOMALY_FRAMES + 1][band] =
            band_centre_hz(band) >= (double)p->level_rows_min_hz
                ? scale_to_byte(band_mean, p->level_scale_low, p->level_scale_high)
                : 0;
        if (band_in_machine_gate(p, band)) {
            gate_sum += band_mean;
            gate_band_count++;
        }
    }
    *machine_gate_out = gate_band_count > 0 ? gate_sum / (float)gate_band_count : NAN;
}

/* Frame t is samples 512 t to 512 t + 639 of the 32000; the last 128 samples belong to none. */
bool anomaly_window_push(anomaly_window_t* window, const anomaly_parameters_t* parameters,
                         const int16_t* samples, size_t sample_count,
                         uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS],
                         float* machine_gate_out) {
    bool window_ended = false;
    for (size_t i = 0; i < sample_count; i++) {
        if (window->frame_count < ANOMALY_FRAMES) {
            window->frame_samples[window->frame_fill++] = samples[i];
            if (window->frame_fill == FRAME_LENGTH) {
                log_mel_frame(window->frame_samples, window->log_mel_frames[window->frame_count++]);
                memmove(window->frame_samples, &window->frame_samples[HOP_LENGTH],
                        (FRAME_LENGTH - HOP_LENGTH) * sizeof(int16_t));
                window->frame_fill = FRAME_LENGTH - HOP_LENGTH;
            }
        }
        if (++window->window_fill == ANOMALY_WINDOW_SAMPLES) {
            finish_window(window, parameters, model_input, machine_gate_out);
            window->frame_fill = window->frame_count = window->window_fill = 0;
            window_ended = true;
        }
    }
    return window_ended;
}

int anomaly_detector_init(anomaly_detector_t* detector, const anomaly_parameters_t* parameters,
                          const int8_t* rows, float* row_lengths) {
    memset(detector, 0, sizeof(*detector));
    detector->parameters = *parameters;
    detector->reference_rows = rows;
    detector->reference_row_lengths = row_lengths;
    for (int r = 0; r < parameters->reference_count; r++) {
        float sum_of_squares = 0.0f;
        for (int v = 0; v < ANOMALY_EMBEDDING_LENGTH; v++) {
            const float value = (float)rows[r * ANOMALY_EMBEDDING_LENGTH + v];
            sum_of_squares += value * value;
        }
        if (sum_of_squares == 0.0f) {
            return -EINVAL;
        }
        row_lengths[r] = sqrtf(sum_of_squares);
    }
    return 0;
}

/* The mean cosine distance to the nearest rows over the threshold. A tie keeps the lower row.
 * False when it is not finite.
 * Reuse: this and the median below score any embedding against stored rows, whatever sensor it
 * came from. Move them to their own file when a second embedding model arrives. */
static bool score_window(anomaly_detector_t* d, const float* embedding) {
    const uint16_t neighbour_count = d->parameters.neighbour_count;
    float sum_of_squares = 0.0f;
    for (int v = 0; v < ANOMALY_EMBEDDING_LENGTH; v++) {
        if (!isfinite(embedding[v])) {
            return false;
        }
        sum_of_squares += embedding[v] * embedding[v];
    }
    const float embedding_length = sqrtf(sum_of_squares);
    if (!(isfinite(embedding_length) && embedding_length > 0.0f)) {
        return false;
    }
    float nearest_cosines[ANOMALY_MAX_NEIGHBOURS];
    uint16_t found_count = 0;
    for (uint16_t r = 0; r < d->parameters.reference_count; r++) {
        const int8_t* row = &d->reference_rows[r * ANOMALY_EMBEDDING_LENGTH];
        float cosine = 0.0f;
        for (int v = 0; v < ANOMALY_EMBEDDING_LENGTH; v++) {
            cosine +=
                (embedding[v] / embedding_length) * ((float)row[v] / d->reference_row_lengths[r]);
        }
        if (found_count == neighbour_count && !(cosine > nearest_cosines[neighbour_count - 1])) {
            continue;
        }
        uint16_t slot = found_count < neighbour_count ? found_count++ : neighbour_count - 1;
        for (; slot > 0 && nearest_cosines[slot - 1] < cosine; slot--) {
            nearest_cosines[slot] = nearest_cosines[slot - 1];
            d->nearest_rows[slot] = d->nearest_rows[slot - 1];
        }
        nearest_cosines[slot] = cosine;
        d->nearest_rows[slot] = r;
    }
    float distance_sum = 0.0f;
    for (int i = 0; i < neighbour_count; i++) {
        distance_sum += 1.0f - nearest_cosines[i];
    }
    const float mean_distance = distance_sum / (float)neighbour_count;
    d->window_score = mean_distance / d->parameters.threshold;
    return isfinite(mean_distance) && isfinite(d->window_score);
}

/* Even counts average the two middle values, each halved first so the sum cannot overflow. */
static float push_score_and_take_median(anomaly_detector_t* d, float score) {
    d->recent_scores[d->next_score_index] = score;
    d->next_score_index = (uint16_t)((d->next_score_index + 1) % d->parameters.median_window_count);
    if (d->recent_score_count < d->parameters.median_window_count) {
        d->recent_score_count++;
    }
    const int count = d->recent_score_count;
    float sorted[ANOMALY_MAX_MEDIAN_WINDOWS];
    for (int i = 0; i < count; i++) {
        int j = i;
        for (; j > 0 && sorted[j - 1] > d->recent_scores[i]; j--) {
            sorted[j] = sorted[j - 1];
        }
        sorted[j] = d->recent_scores[i];
    }
    return count % 2 ? sorted[count / 2] : sorted[count / 2 - 1] / 2.0f + sorted[count / 2] / 2.0f;
}

bool anomaly_gate_is_open(const anomaly_detector_t* detector, float machine_gate_statistic) {
    return isfinite(machine_gate_statistic) &&
           !(machine_gate_statistic < detector->parameters.machine_gate_level);
}

anomaly_state_t anomaly_detector_decide(anomaly_detector_t* detector, float machine_gate_statistic,
                                        const float* embedding) {
    if (anomaly_gate_is_open(detector, machine_gate_statistic) && embedding != NULL &&
        score_window(detector, embedding)) {
        detector->median_score = push_score_and_take_median(detector, detector->window_score);
        return detector->median_score > 1.0f ? ANOMALY_STATE_ANOMALY : ANOMALY_STATE_NORMAL;
    }
    detector->recent_score_count = detector->next_score_index = 0; /* the median starts again */
    return isfinite(machine_gate_statistic) &&
                   !anomaly_gate_is_open(detector, machine_gate_statistic)
               ? ANOMALY_STATE_MACHINE_OFF
               : ANOMALY_STATE_NOT_SCORING;
}

/* A score above the threshold never shows as 100 or below. */
static unsigned score_times_100(float score) {
    if (!(score > 0.0f)) {
        return 0;
    }
    if (score * 100.0f >= 999.0f) {
        return 999;
    }
    const long rounded = lroundf(score * 100.0f);
    return score > 1.0f && rounded < 101 ? 101 : (unsigned)rounded;
}

/* "17:O,-,-,-\r" with the machine off, "17:E,-,-,-\r" for a window that could not be scored, or
 * "17:<N or A>,<median x 100>,<window x 100>,<row>;...;<row>\r". */
int anomaly_format_result(const anomaly_detector_t* detector, anomaly_state_t state, char* out,
                          size_t out_size) {
    if (state != ANOMALY_STATE_NORMAL && state != ANOMALY_STATE_ANOMALY) {
        const int length = snprintf(out, out_size, "17:%c,-,-,-\r",
                                    state == ANOMALY_STATE_MACHINE_OFF ? 'O' : 'E');
        return length < (int)out_size ? length : -1;
    }
    int length =
        snprintf(out, out_size, "17:%c,%u,%u,", state == ANOMALY_STATE_ANOMALY ? 'A' : 'N',
                 score_times_100(detector->median_score), score_times_100(detector->window_score));
    const int neighbour_count = detector->parameters.neighbour_count;
    for (int i = 0; i < neighbour_count && length < (int)out_size; i++) {
        length += snprintf(out + length, out_size - (size_t)length, "%u%c",
                           detector->nearest_rows[i], i + 1 == neighbour_count ? '\r' : ';');
    }
    return length < (int)out_size ? length : -1;
}
