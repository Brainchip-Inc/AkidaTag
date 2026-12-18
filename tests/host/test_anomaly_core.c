/* Host test of anomaly_core.c: the scorer and result frame on made-up rows, the front end on a
 * tone and, given the two files convert_anomaly_golden.py writes, both against an export's
 * golden windows.
 *
 *   test_anomaly_core [<golden_windows.bin> <anomaly_trailer.bin>]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anomaly_core.h"

#define ASSERT(condition)                                                                     \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            fprintf(stderr, "%s:%d: assertion failed: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                                          \
        }                                                                                     \
    } while (0)

#define BLOCK_SAMPLES 320 /* 20 ms, as the capture thread delivers */

static const anomaly_parameters_t test_parameters = {
    .frame_scale_low = -1.0f,
    .frame_scale_high = 1.0f,
    .level_scale_low = -20.0f,
    .level_scale_high = 10.0f,
    .level_rows_min_hz = 0.0f,
    .machine_gate_low_hz = 900.0f, /* holds the centres of bands 17 and 18, 941 Hz and 1017 Hz */
    .machine_gate_high_hz = 1050.0f,
    .machine_gate_level = 0.0f,
    .threshold = 0.5f,
    .neighbour_count = 2,
    .median_window_count = 3,
    .embedding_length = ANOMALY_EMBEDDING_LENGTH,
    .reference_count = 3,
};

static void expect_frame(const anomaly_detector_t* detector, anomaly_state_t state,
                         const char* expected) {
    char frame[64];
    const int length = anomaly_format_result(detector, state, frame, sizeof(frame));
    if (length != (int)strlen(expected) || strcmp(frame, expected) != 0) {
        fprintf(stderr, "frame is \"%s\", expected \"%s\"\n", frame, expected);
        exit(1);
    }
}

/* Rows 0 and 2 point along axis 0 and row 1 along axis 1, so every cosine is exactly 0 or 1. */
static void test_scorer_and_frame(void) {
    static int8_t rows[3 * ANOMALY_EMBEDDING_LENGTH];
    static float row_lengths[3];
    static float along_axis[3][ANOMALY_EMBEDDING_LENGTH];
    anomaly_detector_t detector;

    ASSERT(anomaly_detector_init(&detector, &test_parameters, rows, row_lengths) != 0); /* zeros */
    rows[0] = 100;
    rows[ANOMALY_EMBEDDING_LENGTH + 1] = 100;
    rows[2 * ANOMALY_EMBEDDING_LENGTH] = 50;
    ASSERT(anomaly_detector_init(&detector, &test_parameters, rows, row_lengths) == 0);
    for (int axis = 0; axis < 3; axis++) {
        along_axis[axis][axis] = 2.0f;
    }

    /* Both nearest rows match: distance 0. The tie between rows 0 and 2 keeps row 0 first. */
    ASSERT(anomaly_detector_decide(&detector, 1.0f, along_axis[0]) == ANOMALY_STATE_NORMAL);
    expect_frame(&detector, ANOMALY_STATE_NORMAL, "17:N,0,0,0;2\r");
    /* Distances 0 and 1: their mean 0.5 is the threshold, so the score is 1. Median of 0, 1. */
    ASSERT(anomaly_detector_decide(&detector, 1.0f, along_axis[1]) == ANOMALY_STATE_NORMAL);
    expect_frame(&detector, ANOMALY_STATE_NORMAL, "17:N,50,100,1;0\r");
    /* Unlike every row: score 2. The median of 0, 1, 2 is at the threshold, not above it. */
    ASSERT(anomaly_detector_decide(&detector, 1.0f, along_axis[2]) == ANOMALY_STATE_NORMAL);
    expect_frame(&detector, ANOMALY_STATE_NORMAL, "17:N,100,200,0;1\r");
    /* The oldest score leaves: the median of 2, 1, 2. */
    ASSERT(anomaly_detector_decide(&detector, 1.0f, along_axis[2]) == ANOMALY_STATE_ANOMALY);
    expect_frame(&detector, ANOMALY_STATE_ANOMALY, "17:A,200,200,0;1\r");

    /* A closed gate reports the machine off and starts the median again. */
    ASSERT(anomaly_detector_decide(&detector, -1.0f, NULL) == ANOMALY_STATE_MACHINE_OFF);
    expect_frame(&detector, ANOMALY_STATE_MACHINE_OFF, "17:O,-,-,-\r");
    /* A statistic at the level opens the gate. */
    ASSERT(anomaly_detector_decide(&detector, 0.0f, along_axis[0]) == ANOMALY_STATE_NORMAL);
    expect_frame(&detector, ANOMALY_STATE_NORMAL, "17:N,0,0,0;2\r");

    /* No embedding with the gate open, a NaN in it or all zeros: not scored, and said so. */
    static float unusable[ANOMALY_EMBEDDING_LENGTH];
    ASSERT(anomaly_detector_decide(&detector, 1.0f, NULL) == ANOMALY_STATE_NOT_SCORING);
    ASSERT(anomaly_detector_decide(&detector, 1.0f, unusable) == ANOMALY_STATE_NOT_SCORING);
    unusable[5] = NAN;
    ASSERT(anomaly_detector_decide(&detector, 1.0f, unusable) == ANOMALY_STATE_NOT_SCORING);
    ASSERT(anomaly_detector_decide(&detector, NAN, along_axis[0]) == ANOMALY_STATE_NOT_SCORING);
    expect_frame(&detector, ANOMALY_STATE_NOT_SCORING, "17:E,-,-,-\r");

    /* Just above the threshold never shows as 100, and three digits are the most. */
    detector.median_score = 1.001f;
    detector.window_score = 50.0f;
    expect_frame(&detector, ANOMALY_STATE_ANOMALY, "17:A,101,999,0;2\r");
    char short_frame[8];
    ASSERT(anomaly_format_result(&detector, ANOMALY_STATE_ANOMALY, short_frame,
                                 sizeof(short_frame)) == -1);
    ASSERT(anomaly_format_result(&detector, ANOMALY_STATE_MACHINE_OFF, short_frame,
                                 sizeof(short_frame)) == -1);
}

/* Pushes one window of audio in blocks. True when it ended exactly at the last block. */
static bool push_window(anomaly_window_t* window, const anomaly_parameters_t* parameters,
                        const int16_t* audio, uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS],
                        float* machine_gate) {
    for (int start = 0; start < ANOMALY_WINDOW_SAMPLES; start += BLOCK_SAMPLES) {
        const bool ended = anomaly_window_push(window, parameters, audio + start, BLOCK_SAMPLES,
                                               model_input, machine_gate);
        if (ended != (start + BLOCK_SAMPLES == ANOMALY_WINDOW_SAMPLES)) {
            return false;
        }
    }
    return true;
}

/* A steady 1 kHz tone: bin 40 of the FFT, which band 18 weighs most. */
static void test_front_end_on_a_tone(void) {
    static int16_t audio[ANOMALY_WINDOW_SAMPLES];
    static anomaly_window_t window;
    static uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS];
    float machine_gate = NAN;

    for (int i = 0; i < ANOMALY_WINDOW_SAMPLES; i++) {
        audio[i] = (int16_t)lrint(8000.0 * sin(6.283185307179586 * (double)i / 16.0));
    }
    ASSERT(anomaly_machine_gate_band_count(&test_parameters) == 2);
    for (int repeat = 0; repeat < 2; repeat++) { /* the second window starts clean */
        ASSERT(push_window(&window, &test_parameters, audio, model_input, &machine_gate));
        int loudest_band = 0;
        for (int band = 0; band < ANOMALY_BANDS; band++) {
            ASSERT(model_input[ANOMALY_FRAMES][band] == model_input[ANOMALY_FRAMES + 1][band]);
            if (model_input[ANOMALY_FRAMES][band] > model_input[ANOMALY_FRAMES][loudest_band]) {
                loudest_band = band;
            }
        }
        ASSERT(loudest_band == 18);
        /* Every frame of a steady tone sits at its band's mean: the middle of the byte range. */
        for (int frame = 0; frame < ANOMALY_FRAMES; frame++) {
            ASSERT(model_input[frame][18] == 127 || model_input[frame][18] == 128);
        }
        ASSERT(machine_gate > 0.0f &&
               anomaly_gate_is_open(&(anomaly_detector_t){.parameters = test_parameters},
                                    machine_gate));
    }
}

static uint8_t* read_whole_file(const char* path, size_t* length_out) {
    FILE* file = fopen(path, "rb");
    if (file == NULL || fseek(file, 0, SEEK_END) != 0) {
        fprintf(stderr, "cannot open %s\n", path);
        exit(1);
    }
    *length_out = (size_t)ftell(file);
    rewind(file);
    uint8_t* bytes = malloc(*length_out + 1);
    ASSERT(bytes != NULL && fread(bytes, 1, *length_out, file) == *length_out);
    fclose(file);
    return bytes;
}

/* The file layouts are those convert_anomaly_golden.py writes. This host is little-endian. */
static void test_against_the_export(const char* golden_path, const char* trailer_path) {
    enum {
        GOLDEN_WINDOW_BYTES = ANOMALY_WINDOW_SAMPLES * 2 + ANOMALY_ROWS * ANOMALY_BANDS +
        ANOMALY_EMBEDDING_LENGTH * 4 + 8
    };
    size_t golden_length, trailer_length;
    const uint8_t* golden = read_whole_file(golden_path, &golden_length);
    const uint8_t* trailer = read_whole_file(trailer_path, &trailer_length);

    /* The trailer as anomaly_app.cpp reads it: the footer finds the body, whose first 44 bytes
     * are the parameters and whose next bytes are the reference rows. */
    anomaly_parameters_t parameters;
    uint32_t body_length;
    ASSERT(trailer_length >= 16 && memcmp(trailer + trailer_length - 16, "ANR1", 4) == 0);
    memcpy(&body_length, trailer + trailer_length - 8, 4);
    ASSERT(body_length == trailer_length - 16 && body_length >= sizeof(parameters));
    memcpy(&parameters, trailer, sizeof(parameters));
    ASSERT(parameters.embedding_length == ANOMALY_EMBEDDING_LENGTH);
    const size_t version_1_body_length =
        sizeof(parameters) + (size_t)parameters.reference_count * ANOMALY_EMBEDDING_LENGTH +
        ANOMALY_ROWS * ANOMALY_BANDS + 4;
    /* Version 2 adds the map: 4 bytes per reference row. */
    ASSERT(body_length == version_1_body_length ||
           body_length == version_1_body_length + (size_t)parameters.reference_count * 4);
    ASSERT(parameters.neighbour_count <= ANOMALY_MAX_NEIGHBOURS);
    float* row_lengths = malloc(parameters.reference_count * sizeof(float));
    anomaly_detector_t detector;
    ASSERT(row_lengths != NULL &&
           anomaly_detector_init(&detector, &parameters,
                                 (const int8_t*)trailer + sizeof(parameters), row_lengths) == 0);

    uint32_t window_count;
    memcpy(&window_count, golden, 4);
    ASSERT(window_count > 0 && golden_length == 4 + (size_t)window_count * GOLDEN_WINDOW_BYTES);

    static int16_t audio[ANOMALY_WINDOW_SAMPLES];
    static anomaly_window_t window;
    static uint8_t model_input[ANOMALY_ROWS][ANOMALY_BANDS];
    int windows_with_a_differing_byte = 0, differing_bytes = 0, largest_difference = 0;
    for (uint32_t w = 0; w < window_count; w++) {
        const uint8_t* at = golden + 4 + (size_t)w * GOLDEN_WINDOW_BYTES;
        float embedding[ANOMALY_EMBEDDING_LENGTH], golden_score, golden_machine_gate, machine_gate;
        memcpy(audio, at, sizeof(audio));
        const uint8_t* golden_input = at + sizeof(audio);
        memcpy(embedding, golden_input + sizeof(model_input), sizeof(embedding));
        memcpy(&golden_score, golden_input + sizeof(model_input) + sizeof(embedding), 4);
        memcpy(&golden_machine_gate, golden_input + sizeof(model_input) + sizeof(embedding) + 4, 4);

        ASSERT(push_window(&window, &parameters, audio, model_input, &machine_gate));
        int differing_in_window = 0;
        for (size_t i = 0; i < sizeof(model_input); i++) {
            const int difference = abs((int)(&model_input[0][0])[i] - (int)golden_input[i]);
            differing_in_window += difference != 0;
            largest_difference = difference > largest_difference ? difference : largest_difference;
        }
        windows_with_a_differing_byte += differing_in_window != 0;
        differing_bytes += differing_in_window;
        ASSERT(fabsf(machine_gate - golden_machine_gate) <= 1e-4f);

        /* The gate is held open so that every golden embedding is scored. */
        const anomaly_state_t state =
            anomaly_detector_decide(&detector, parameters.machine_gate_level, embedding);
        ASSERT(state == ANOMALY_STATE_NORMAL || state == ANOMALY_STATE_ANOMALY);
        ASSERT(fabsf(detector.window_score - golden_score) <= 1e-4f);
        ASSERT((detector.window_score > 1.0f) == (golden_score > 1.0f));
    }
    printf(
        "golden: %u windows, %d with a differing input byte, %d differing bytes, largest "
        "difference %d\n",
        (unsigned)window_count, windows_with_a_differing_byte, differing_bytes, largest_difference);
    /* A byte may land one off where the export's float32 sits on a rounding edge. */
    ASSERT(largest_difference <= 1 && differing_bytes <= 8);
}

int main(int argc, char** argv) {
    ASSERT(anomaly_front_end_init() == 0);
    test_scorer_and_frame();
    test_front_end_on_a_tone();
    if (argc == 3) {
        test_against_the_export(argv[1], argv[2]);
    }
    printf("test_anomaly_core passed\n");
    return 0;
}
