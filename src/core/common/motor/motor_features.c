#include "motor_features.h"

#include <math.h>
#include <string.h>

/* Fixed training-set 99.9th percentiles (akida_stft_u8.npz, "scales"). */
const float motor_scales[MOTOR_AXES] = {
    0.26086849f, /* ax */
    0.25552532f, /* ay */
    0.17346129f, /* az */
    0.87876558f, /* gx */
    1.27606010f, /* gy */
    0.99222612f, /* gz */
};

/* ---------------------------------------------------------------------- */
/* Not-a-knot cubic spline                                                */
/* ---------------------------------------------------------------------- */

/* Work space. The IMU thread is the only caller, so it is static to keep the
 * thread stack small. */
static float sp_a[MOTOR_MAX_KNOTS][MOTOR_MAX_KNOTS];
static float sp_b[MOTOR_MAX_KNOTS][3];

/* Solve A x = b in place (partial pivoting), three right-hand sides.
 * The solution is left in sp_b. Returns -1 when A is singular. */
static int sp_solve(int n) {
    for (int c = 0; c < n; c++) {
        int p = c;
        float best = fabsf(sp_a[c][c]);
        for (int r = c + 1; r < n; r++) {
            float v = fabsf(sp_a[r][c]);
            if (v > best) {
                best = v;
                p = r;
            }
        }
        if (best < 1e-12f) {
            return -1;
        }
        if (p != c) {
            for (int k = 0; k < n; k++) {
                float t = sp_a[c][k];
                sp_a[c][k] = sp_a[p][k];
                sp_a[p][k] = t;
            }
            for (int k = 0; k < 3; k++) {
                float t = sp_b[c][k];
                sp_b[c][k] = sp_b[p][k];
                sp_b[p][k] = t;
            }
        }
        float inv = 1.0f / sp_a[c][c];
        for (int r = c + 1; r < n; r++) {
            float f = sp_a[r][c] * inv;
            if (f == 0.0f) {
                continue;
            }
            for (int k = c; k < n; k++) {
                sp_a[r][k] -= f * sp_a[c][k];
            }
            for (int k = 0; k < 3; k++) {
                sp_b[r][k] -= f * sp_b[c][k];
            }
        }
    }
    for (int r = n - 1; r >= 0; r--) {
        for (int k = 0; k < 3; k++) {
            float s = sp_b[r][k];
            for (int c = r + 1; c < n; c++) {
                s -= sp_a[r][c] * sp_b[c][k];
            }
            sp_b[r][k] = s / sp_a[r][r];
        }
    }
    return 0;
}

int motor_gyro_upsample(const float* kx, const float (*ky)[3], int n, int len,
                        float (*out)[MOTOR_WIN_LEN]) {
    if (kx == NULL || ky == NULL || out == NULL || n < 4 || n > MOTOR_MAX_KNOTS || len < 1 ||
        len > MOTOR_WIN_LEN) {
        return -1;
    }
    float h[MOTOR_MAX_KNOTS];
    for (int i = 0; i + 1 < n; i++) {
        h[i] = kx[i + 1] - kx[i];
        if (!(h[i] > 0.0f)) {
            return -1;
        }
    }

    /* Second derivatives M at the knots. */
    for (int i = 0; i < n; i++) {
        memset(sp_a[i], 0, sizeof(float) * (size_t)n);
        sp_b[i][0] = sp_b[i][1] = sp_b[i][2] = 0.0f;
    }
    /* not-a-knot: third derivative continuous at the second knot ... */
    sp_a[0][0] = h[1];
    sp_a[0][1] = -(h[0] + h[1]);
    sp_a[0][2] = h[0];
    /* ... and at the second-last knot. */
    sp_a[n - 1][n - 3] = h[n - 2];
    sp_a[n - 1][n - 2] = -(h[n - 3] + h[n - 2]);
    sp_a[n - 1][n - 1] = h[n - 3];
    for (int i = 1; i < n - 1; i++) {
        sp_a[i][i - 1] = h[i - 1];
        sp_a[i][i] = 2.0f * (h[i - 1] + h[i]);
        sp_a[i][i + 1] = h[i];
        for (int k = 0; k < 3; k++) {
            sp_b[i][k] = 6.0f * ((ky[i + 1][k] - ky[i][k]) / h[i] - (ky[i][k] - ky[i - 1][k]) / h[i - 1]);
        }
    }
    if (sp_solve(n) != 0) {
        return -1;
    }

    int seg = 0;
    for (int j = 0; j < len; j++) {
        float x = (float)j;
        while (seg < n - 2 && x >= kx[seg + 1]) {
            seg++;
        }
        float hh = h[seg];
        float a = (kx[seg + 1] - x);
        float b = (x - kx[seg]);
        for (int k = 0; k < 3; k++) {
            float m0 = sp_b[seg][k], m1 = sp_b[seg + 1][k];
            float y0 = ky[seg][k], y1 = ky[seg + 1][k];
            out[k][j] = m0 * a * a * a / (6.0f * hh) + m1 * b * b * b / (6.0f * hh) +
                        (y0 / hh - m0 * hh / 6.0f) * a + (y1 / hh - m1 * hh / 6.0f) * b;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------- */
/* STFT                                                                   */
/* ---------------------------------------------------------------------- */

static float t_hann[MOTOR_STFT_NPERSEG];
static float t_cos[MOTOR_STFT_NPERSEG];
static float t_sin[MOTOR_STFT_NPERSEG];
static float t_scale;
static bool t_ready;

static void tables_init(void) {
    const double two_pi = 6.283185307179586476925286766559;
    double wsum = 0.0;
    for (int n = 0; n < MOTOR_STFT_NPERSEG; n++) {
        double ang = two_pi * (double)n / (double)MOTOR_STFT_NPERSEG;
        /* periodic Hann, like scipy.signal.get_window("hann", 64) */
        double w = 0.5 - 0.5 * cos(ang);
        t_hann[n] = (float)w;
        t_cos[n] = (float)cos(ang);
        t_sin[n] = (float)sin(ang);
        wsum += w;
    }
    /* scipy.signal.stft scaling="spectrum": divide by the window sum */
    t_scale = (float)(1.0 / wsum);
    t_ready = true;
}

void motor_stft_logmag(const float x[MOTOR_WIN_LEN],
                       float out[MOTOR_STFT_BINS][MOTOR_STFT_FRAMES]) {
    if (!t_ready) {
        tables_init();
    }
    float seg[MOTOR_STFT_NPERSEG];
    for (int f = 0; f < MOTOR_STFT_FRAMES; f++) {
        const float* src = &x[f * MOTOR_STFT_STEP];
        for (int n = 0; n < MOTOR_STFT_NPERSEG; n++) {
            seg[n] = src[n] * t_hann[n];
        }
        for (int k = 0; k < MOTOR_STFT_BINS; k++) {
            float re = 0.0f, im = 0.0f;
            for (int n = 0; n < MOTOR_STFT_NPERSEG; n++) {
                int idx = (k * n) & (MOTOR_STFT_NPERSEG - 1);
                re += seg[n] * t_cos[idx];
                im -= seg[n] * t_sin[idx];
            }
            float mag = sqrtf(re * re + im * im) * t_scale;
            out[k][f] = log1pf(mag);
        }
    }
}

/* ---------------------------------------------------------------------- */
/* Window -> model input                                                  */
/* ---------------------------------------------------------------------- */

motor_feat_status_t motor_features_build(float win[MOTOR_AXES][MOTOR_WIN_LEN], float idle_rms_g,
                                         uint8_t out[MOTOR_INPUT_H][MOTOR_INPUT_W][MOTOR_INPUT_C],
                                         float* ac_rms_g) {
    /* DC / gravity removal, per axis. */
    for (int a = 0; a < MOTOR_AXES; a++) {
        float sum = 0.0f;
        for (int i = 0; i < MOTOR_WIN_LEN; i++) {
            sum += win[a][i];
        }
        float mean = sum / (float)MOTOR_WIN_LEN;
        for (int i = 0; i < MOTOR_WIN_LEN; i++) {
            win[a][i] -= mean;
        }
    }

    /* Idle gate: RMS of the AC accelerometer samples, all three axes. */
    float ss = 0.0f;
    for (int a = 0; a < 3; a++) {
        for (int i = 0; i < MOTOR_WIN_LEN; i++) {
            ss += win[a][i] * win[a][i];
        }
    }
    float rms = sqrtf(ss / (float)(3 * MOTOR_WIN_LEN));
    if (ac_rms_g != NULL) {
        *ac_rms_g = rms;
    }
    if (rms < idle_rms_g) {
        return MOTOR_FEAT_IDLE;
    }

    static float spec[MOTOR_STFT_BINS][MOTOR_STFT_FRAMES];
    for (int a = 0; a < MOTOR_AXES; a++) {
        motor_stft_logmag(win[a], spec);
        const float inv = 255.0f / motor_scales[a];
        const int row0 = (a < 3) ? 0 : MOTOR_STFT_BINS; /* accel on top, gyro below */
        const int ch = a % 3;
        for (int k = 0; k < MOTOR_STFT_BINS; k++) {
            for (int f = 0; f < MOTOR_STFT_FRAMES; f++) {
                float v = spec[k][f] * inv;
                if (v < 0.0f) {
                    v = 0.0f;
                } else if (v > 255.0f) {
                    v = 255.0f;
                }
                out[row0 + k][f][ch] = (uint8_t)(v + 0.5f);
            }
        }
    }
    return MOTOR_FEAT_OK;
}
