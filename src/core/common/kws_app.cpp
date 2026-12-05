/*
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
 */
#include <infra/system.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/crc.h>
#include <new>
#include "akd_spi_flash_handler.h"
#include "akida.h"
#include "infer_utils.h"
#include "kws_inputs.h"
#include "nrf_spi.h"

extern "C" {
#include "audio_processor.h"
#include "ble_services/ble_initialization.h"
#include "ble_services/edge_learning.h"
#include "ble_services/file_transfer.h"
#include "ble_services/kws_state_service.h"
#include "error.h"
#include "kws_app.h"
#include "kws_config.h"
#include "kws_edge_labels.h"
/* gpio.h guards its own AkidaTag-only contents and provides no-op inlines for the
 * rest (akd_wake_get / akd_wake_put / akd_wake_count), so it is included for
 * both boards. infer() takes wake references unguarded. */
#include "gpio/gpio.h"
#ifdef CONFIG_AKIDATAG_BOARD
#include "current_ic/current_ic.h"
#endif
#include "led_init.h"
#include "littlefs_storage.h"
#include "pdm_mic.h"
}

// Extern variables for audio processor configuration
extern int rms_threshold;
extern int speech_active_time_ms;

extern "C" {
int file_transfer_load_meta(int app_idx, model_meta_t* meta_out);
int infer(int app_index_l);
}

LOG_MODULE_REGISTER(kws_app, LOG_LEVEL_INF);

#ifdef CONFIG_AKIDATAG_BOARD
/* Thread for processing Akida async results */
#define AKD_ASYNC_STACK_SIZE 2048
#define AKD_ASYNC_PRIORITY 5
K_THREAD_STACK_DEFINE(akd_async_stack, AKD_ASYNC_STACK_SIZE);
static struct k_thread akd_async_thread_data;
static k_tid_t akd_async_tid;
#endif
/*
FLash offset indices
KWS - 0
*/

static void reset_kws_spectrogram(void);

/** Input batch size, picked an arbitrary value */
#define INPUT_BATCH_SIZE (CONFIG_BATCH_SIZE)
#define GET_SEC_TO_USEC(x) (x * 1000000)

#define AKIDA_FREQUENCY_MHZ 400

#define SAMPLING_RATE CONFIG_SAMPLING_RATE

#define MFCC_SAMPLE_COUNT CONFIG_MFCC_SAMPLE_COUNT

#define NUM_INA_BUFF (2)
#define NUM_INA_SAMPLES (50)
#define INA_BUFF_MESH_OFFSET(idx) (idx)
#define INA_BUFF_IO_OFFSET(idx) (NUM_INA_SAMPLES + idx)

/** Possible states of the application */
#define STATE_COUNT (4)
/** Inference mode */
#define STATE_INFERENCE (0)
/** Learning class selection mode */
#define STATE_LEARN_SELECT (1)
/** Learning mode */
#define STATE_LEARNING (2)
/** No operation mode */
#define STATE_STOPPED (3)

/** long button pressed event */
#define LONG_PRESS_EVENT 0

/** short button pressed event */
#define SHORT_PRESS_EVENT 1

#define LEARN_WEIGHTS_FILE_NAME "/ext/kwswts.bin"

#define USER_INPUT_LP(BUTTON_ID) (LONG_PRESS_EVENT + (BUTTON_ID * 2))
#define USER_INPUT_SP(BUTTON_ID) (SHORT_PRESS_EVENT + (BUTTON_ID * 2))

#define CONFIG_USER_BUTTON_COUNT 2

/** Experimentally determined energy_threshold */
#define DEFAULT_ENERGY_THRESHOLD 666
/** Experimentally determined first binary of MFCC spectogram */
#define DEFAULT_BIN0_THRESHOLD -39
/** Learning delay is set to an arbitrary value */
#define DEFAULT_LEARNING_DELAY 1000

/*Akida Async */
#define DEFAULT_API_SELECTION_ASYNC 1
/*Akida Sync */
#define DEFAULT_API_SELECTION_SYNC 0

/** Timeout for enqueue operation in milliseconds */
#define ENQUEUE_TIMEOUT_MS 5000
/** Default KWS API mode (Async) */
static uint8_t kws_api_selection = DEFAULT_API_SELECTION_ASYNC;

static uint64_t last_trigger_time_ms = 0ULL;
int verbose_on = 0;
/** Current state of the application */
static uint32_t cur_kws_edge_state = STATE_STOPPED;
/** Class id of the first edge learning class; they are the model's last classes */
static uint32_t edge_first_class = 0;
/** Edge learning class selected for learning, counted from edge_first_class */
static uint32_t edge_selected_class = 0;
/** Whether inference resumes when edge learning ends: it was running as edge learning began,
 *  unless a deploy command ending it asked otherwise */
static bool resume_inference_after_learning = false;

static bool is_kws_inference_started = false;

/** learn weights size */
static uint32_t mesh_learn_weights_size = 0;

/** Timestamp of last sample enqueued for learning */
static uint64_t last_learn_ts = 0;
/*---------------------------------------------------------------------------
 * Structured Edge Learning - sub-state machine, capture buffer, augmentation
 *---------------------------------------------------------------------------*/

/** Sub-states within STATE_LEARNING for structured multi-utterance flow */
typedef enum {
    LEARN_SUB_WAITING_FOR_SPEECH, /**< Prompting user, waiting for speech */
    LEARN_SUB_CAPTURING,          /**< Speech detected, accumulating MFCC frames */
    LEARN_SUB_PROCESSING,         /**< Speech ended, generating augmented samples */
    LEARN_SUB_COMPLETE            /**< All utterances done */
} learn_sub_state_t;

#define LEARN_CAPTURE_MAX_FRAMES 80 /**< ~1.6s of MFCC frames */
#define LEARN_NUM_UTTERANCES 5      /**< User must speak keyword this many times */
#define LEARN_SILENCE_TIMEOUT_MS                 \
    5000 /**< No-speech timeout before re-prompt \
          */
#define LEARN_SPEECH_END_GAP_MS                                                   \
    500                                 /**< Gap after last MFCC cb to detect end \
                                         */
#define LEARN_SPEECH_ACTIVE_TIME_MS 400 /**< Shorter VAD timeout during learning */
#define LEARN_MIN_KEYWORD_FRAMES 10     /**< ~200ms minimum utterance */
#define LEARN_NUM_AUG_TYPES 8           /**< Number of augmentation types to cycle */

typedef struct {
    learn_sub_state_t sub_state;
    uint8_t current_utterance; /**< 0 to LEARN_NUM_UTTERANCES-1 */
    bool speech_detected;
    uint16_t total_fit_calls;             /**< Running total (up to 150) */
    uint16_t augmentations_per_utterance; /**< 2 * g_num_neurons_per_class */
    uint8_t dummy[2];
    uint64_t waiting_since_ts; /**< When we started waiting for speech */
    uint64_t last_callback_ts; /**< Last time learning_on_spectrogram fired */
    float captured_mfcc[LEARN_CAPTURE_MAX_FRAMES][SPECTROGRAM_RES]; /**< ~3.2KB */
    int capture_write_idx; /**< Write index into captured_mfcc */
    int current_aug_idx;   /**< Which augmentation is currently in-flight */
    int num_augs;          /**< Total augmentations for this utterance */
    int keyword_len;       /**< Trimmed keyword length (needed by fetch handler) */
} structured_learn_state_t;

static structured_learn_state_t learn_state;

/** Saved speech_active_time_ms value to restore when leaving learning mode */
static int saved_speech_active_time_ms;

/** Spectrogram index at the time of the most recent do_inference() call */
static int current_spectrogram_index = 0;

/** Simple LCG PRNG for augmentation randomness */
static uint32_t learn_rng_state;
static float learn_rand_float(void) {
    learn_rng_state = learn_rng_state * 1664525u + 1013904223u;
    return (float)(learn_rng_state & 0xFFFF) / 65535.0f;
}

static inline uint8_t clamp_uint8(float v) {
    if (v < 0.0f)
        return 0;
    if (v > 255.0f)
        return 255;
    return (uint8_t)v;
}

/* ---------------------------------------------------------------------------
 * AKD1500 wake references held by this application
 *
 * gpio.c counts the holders that need the AKD1500 running and drives the SLEEP
 * pin off that count (see akd_wake_get). Most call sites below take a reference
 * and hand it straight back on the same path, but two holders cannot pair
 * theirs by control flow, so each gets a small owner that makes taking and
 * returning idempotent:
 *
 *  - the async KWS inference: taken on the audio thread before akida_enqueue(),
 *    handed back on akd_async_thread once the matching fetch completes, and
 *    handed back by that same thread when a fetch never arrives at all;
 *  - the learning session: taken when an utterance starts processing, handed
 *    back by kws_set_edge_state() on any transition out of STATE_LEARNING.
 *
 * Both are read-modify-written from different threads (audio,
 * akd_async_thread, the system workqueue, the shell) and each has to decide
 * whether to touch the gpio.c count, so the decision and the call are made
 * together under this lock. None of them run in ISR context.
 * ------------------------------------------------------------------------ */
K_MUTEX_DEFINE(akd_wake_owner_lock);

static bool akd_learn_wake_held;

/* One reference per inference handed to akida_enqueue() on the async path,
 * with the moment it was taken, oldest first. Counted rather than flagged
 * because nothing stops a second utterance being enqueued while the first is
 * still in flight, and timestamped because the only safe reason to reclaim one
 * of these is that THAT enqueue has outlived its own budget.
 *
 * The AKD1500 completes enqueued inferences in order, so a fetch retires the
 * oldest entry. Which physical inference an entry belongs to does not matter -
 * what has to stay right is the number outstanding, because that is what holds
 * the pin.
 *
 * Sized well above the one or two inferences the audio thread can have in
 * flight. A reference taken while the ring is full is still taken, because the
 * chip must stay awake for it, but carries no deadline and so can never be
 * reclaimed by the timeout path: leaking a reference costs power and shows up
 * in the wake count, whereas dropping a live one clock-gates the chip
 * mid-inference and yields a wrong keyword with no error at all. */
#define AKD_ASYNC_WAKE_MAX 8

/* How long an enqueued inference may go without its completion interrupt before
 * its wake reference is treated as stranded, measured from that reference's own
 * timestamp. */
#define AKD_ASYNC_FETCH_TIMEOUT_MS 5000

static int64_t akd_async_wake_ts[AKD_ASYNC_WAKE_MAX];
static unsigned int akd_async_wake_first;
static unsigned int akd_async_wake_tracked;
static unsigned int akd_async_wake_untracked;

static void akd_async_wake_take(void) {
    bool overflow = false;

    k_mutex_lock(&akd_wake_owner_lock, K_FOREVER);
    akd_wake_get();
    if (akd_async_wake_tracked < AKD_ASYNC_WAKE_MAX) {
        unsigned int slot = (akd_async_wake_first + akd_async_wake_tracked) % AKD_ASYNC_WAKE_MAX;
        akd_async_wake_ts[slot] = k_uptime_get();
        akd_async_wake_tracked++;
    } else {
        akd_async_wake_untracked++;
        overflow = true;
    }
    k_mutex_unlock(&akd_wake_owner_lock);

    if (overflow) {
        LOG_ERR(
            "more than %d async inferences in flight; this wake reference has "
            "no deadline and will only be handed back by a fetch",
            AKD_ASYNC_WAKE_MAX);
    }
}

/* Hand back the reference belonging to one completed (or abandoned) inference,
 * retiring the oldest outstanding entry. Silent when none is outstanding, so an
 * abort path may call it without having to know whether the fetch already
 * claimed it. */
static void akd_async_wake_give(void) {
    k_mutex_lock(&akd_wake_owner_lock, K_FOREVER);
    if (akd_async_wake_tracked > 0) {
        akd_async_wake_first = (akd_async_wake_first + 1) % AKD_ASYNC_WAKE_MAX;
        akd_async_wake_tracked--;
        akd_wake_put();
    } else if (akd_async_wake_untracked > 0) {
        akd_async_wake_untracked--;
        akd_wake_put();
    }
    k_mutex_unlock(&akd_wake_owner_lock);
}

#ifdef CONFIG_AKIDATAG_BOARD
/* Hand back the reference of any enqueued inference that has outlived its own
 * AKD_ASYNC_FETCH_TIMEOUT_MS, and only those.
 *
 * akd_async_sem_take() timing out is NOT evidence that a completion interrupt
 * is missing: its window free-runs from the previous loop iteration, so it can
 * expire microseconds after a perfectly healthy enqueue. Deciding staleness
 * from the wait rather than from the enqueue is what let a live reference be
 * dropped, gating the chip mid-inference. So the deadline is per reference,
 * measured from when that reference was taken, and the entries are ordered
 * oldest first: once the head is not stale, nothing behind it is either.
 *
 * Only akd_async_thread calls this. */
static void akd_async_wake_reap_stranded(void) {
    const int64_t now = k_uptime_get();

    for (;;) {
        int64_t held_ms;

        k_mutex_lock(&akd_wake_owner_lock, K_FOREVER);
        if (akd_async_wake_tracked == 0) {
            k_mutex_unlock(&akd_wake_owner_lock);
            return;
        }
        held_ms = now - akd_async_wake_ts[akd_async_wake_first];
        if (held_ms < AKD_ASYNC_FETCH_TIMEOUT_MS) {
            k_mutex_unlock(&akd_wake_owner_lock);
            return;
        }
        akd_async_wake_first = (akd_async_wake_first + 1) % AKD_ASYNC_WAKE_MAX;
        akd_async_wake_tracked--;
        akd_wake_put();
        k_mutex_unlock(&akd_wake_owner_lock);

        LOG_WRN(
            "async fetch never arrived: handed back an AKD1500 wake reference "
            "held for %d ms",
            (int)held_ms);
    }
}

/* Reclaim every outstanding async reference regardless of deadline.
 *
 * Sound only on the teardown path. akd_async_thread is the only thing that ever
 * retires these, so once it has exited no fetch and no reap can hand them back
 * and they would pin the AKD1500 awake for the rest of the boot session - which
 * is exactly what a switch to sync mode used to do, since it stops the thread
 * and creates no replacement. Call only after the thread has been joined:
 * running this while it is alive would race its own akd_async_wake_give() and
 * release the same reference twice. */
static void akd_async_wake_reclaim_all(void) {
    unsigned int stranded;

    /* Timed rather than K_FOREVER, uniquely among the users of this lock: this is
     * the one call site that can run after the abort fallback below, and a thread
     * aborted inside a critical section keeps the mutex. Blocking here would turn
     * a power leak into a hang of the BLE model-update path that called
     * akida_init(). Uncontended this takes well under a millisecond. */
    if (k_mutex_lock(&akd_wake_owner_lock, K_MSEC(100)) != 0) {
        LOG_ERR(
            "could not reclaim async wake references: akd_wake_owner_lock is "
            "held; the AKD1500 may not sleep again");
        return;
    }
    stranded = akd_async_wake_tracked + akd_async_wake_untracked;
    for (unsigned int i = 0; i < stranded; i++) {
        akd_wake_put();
    }
    akd_async_wake_first = 0;
    akd_async_wake_tracked = 0;
    akd_async_wake_untracked = 0;
    k_mutex_unlock(&akd_wake_owner_lock);

    if (stranded) {
        LOG_WRN(
            "async mode torn down with %u inference wake reference(s) "
            "outstanding; reclaimed",
            stranded);
    }
}
#endif

/* Holds a wake reference for a scope. infer() leaves by any of ten paths and
 * every one of them has to hand the reference back. */
class AkdWakeScope {
   public:
    AkdWakeScope() {
        akd_wake_get();
    }
    ~AkdWakeScope() {
        akd_wake_put();
    }
    AkdWakeScope(const AkdWakeScope&) = delete;
    AkdWakeScope& operator=(const AkdWakeScope&) = delete;
};

/** Work items for structured learning */
static void learn_speech_end_handler(struct k_work* work);
static void learn_process_handler(struct k_work* work);
static K_WORK_DELAYABLE_DEFINE(learn_speech_end_work, learn_speech_end_handler);
static K_WORK_DEFINE(learn_process_work, learn_process_handler);

/* The single writer of cur_kws_edge_state.
 *
 * The learning session's wake reference is taken per utterance in
 * learn_process_handler() and can only be handed back once the state machine
 * has actually left STATE_LEARNING. Hanging that release off switch_mode()
 * alone was wrong: switch_mode() is not the only writer. kws_app_start(),
 * kws_app_stop() (which the phone reaches through CMD_DEPLOY_STOP, and seven
 * shell paths reach directly) and initiate_kws_inference() all move the state
 * themselves, and a learning session cut short by any of them stranded the
 * reference, so the AKD1500 never slept again with nothing logged to say why.
 *
 * Routing every write through here puts the release on the transition itself,
 * where no direct assignment can bypass it.
 *
 * The write happens UNDER akd_wake_owner_lock, and akd_learn_wake_take() tests
 * the state under that same lock, so the two cannot interleave: a take either
 * sees STATE_LEARNING, in which case the release below is guaranteed to find
 * the reference held, or it sees the state that replaced it and takes nothing.
 * Without that pairing a take running on the system workqueue could land just
 * after a transition driven from the BT RX or shell thread, and its reference
 * would have no route home.
 *
 * A caller that keeps touching the AKD1500 after the transition must hold a
 * reference of its own: learning_on_user_input() reads the learned weights out
 * of the Akida mesh after switch_mode() returns, which is why it opens an
 * AkdWakeScope for the whole handler. */
static void kws_set_edge_state(uint32_t next) {
    bool left_learning;

    k_mutex_lock(&akd_wake_owner_lock, K_FOREVER);
    const uint32_t prev = cur_kws_edge_state;
    cur_kws_edge_state = next;
    left_learning = (prev == STATE_LEARNING && next != STATE_LEARNING);
    if (left_learning && akd_learn_wake_held) {
        akd_learn_wake_held = false;
        akd_wake_put();
    }
    k_mutex_unlock(&akd_wake_owner_lock);

    if (prev != next) {
        kws_state_report();
    }

    if (left_learning) {
        /* The session is over, so no queued learning work may still run: without
         * this, kws_app_stop() left learn_speech_end_work armed and it went on
         * submitting learn_process_work into a stopped app. Cancelled outside the
         * lock, and the handlers re-check the state themselves because neither
         * cancel waits for an instance that is already running. */
        k_work_cancel_delayable(&learn_speech_end_work);
        k_work_cancel(&learn_process_work);
    }
}

/* Take the learning session's single wake reference, but only while that
 * session is still live. Returns true if the reference is held on return.
 *
 * The state test shares akd_wake_owner_lock with kws_set_edge_state(), which is
 * what makes "still live" a decision rather than a guess: see the comment
 * above. A caller that gets false must not touch the AKD1500, because nothing
 * is keeping it awake. */
static bool akd_learn_wake_take(void) {
    k_mutex_lock(&akd_wake_owner_lock, K_FOREVER);
    const bool live = (cur_kws_edge_state == STATE_LEARNING);
    if (live && !akd_learn_wake_held) {
        akd_learn_wake_held = true;
        akd_wake_get();
    }
    k_mutex_unlock(&akd_wake_owner_lock);
    return live;
}

/** Forward declarations for structured learning */
static void complete_structured_learning(void);
/* Forward declarations */
static void learn_utterance_complete(void);

/**
 *  Pointer to individual novel class learn weights data.
 */
uint8_t* learn_weights_buff_ptr;

/**
 * Learn Weights structure declaration.
 */
typedef struct _learn_weights {
    /** this will hold the size of the learn weights data */
    int32_t learn_weights_size;
    /** this will tell if the present data pointed by learn_weights_buff_ptr
     * a valid learned data
     */
    uint32_t label_learnt_val;
} learn_weights;

/**
 * What identifies an installed model package exactly.
 */
typedef struct _model_identity {
    /** CRC of the model's header and program info */
    uint32_t info_crc;
    /** CRC of the model's program data */
    uint32_t data_crc;
} model_identity;

/**
 * Saved learn Weights structure declaration.
 *
 */
typedef struct _saved_learn_weights {
    /** this will hold the CRC of the complete structure */
    uint32_t crc;
    /** this will hold the size of the data (learned weights) along with CRC to be
     * stored in flash
     */
    uint32_t total_saved_learn_weights_size;
    /** the model the weights were learned on, the only one they are applied to */
    model_identity model;
    /** this will hold the size learn_weights data information */
    learn_weights learn_weights_data;
} saved_learn_weights;

/** The edge learning model installed, which new learned weights belong to */
static model_identity edge_model;

/**
 * This pointer points saved_learn_weights structure data. The learned weights
 * are stored right after the size of saved_learn_weights structure data.
 * learn_weights_buff_ptr points to the learned weights
 * address.
 */

static saved_learn_weights* saved_learn_weights_ptr = NULL;
/** Held while the learned weights buffers are replaced, so a state report
 *  never reads a freed one */
static K_MUTEX_DEFINE(learned_weights_lock);

static int32_t save_weights_from_mesh(uint8_t* lbl_wts_ptr, uint32_t size);

/**
 * This pointer points base label weights data.
 */
static uint8_t* base_labels_wts_ptr = NULL;

/** Spectrogram holding the required spectrogram for inference (prior to
  normalization) */
static float __aligned(4) spectrogram[SPECTROGRAM_COUNT][SPECTROGRAM_RES];
/** spectrogram dimensions */
static uint8_t __aligned(4) spectrogram_dims[2] = {SPECTROGRAM_COUNT, SPECTROGRAM_RES};

/** Last class detected */
static int current_class = -1;

/** data structure to represent possible actions in a state */
typedef struct {
    /**
     * @brief Invoked in Inference/learning mode on availability of mfcc output.
     * if state machine is in Inference mode it performs inference.
     *
     * @param input       - input sample data
     * @param input_shape - shape of input data
     */
    int32_t (*on_mfcc_output)(uint8_t* input, uint32_t* input_shape);

    /**
     * @brief Invoked on user input.
     * Based on the user input identified corresponding event callback function is
     * invoked.
     *
     * @param input_type  - type of input user input identified
     */
    void (*on_user_input)(int input_type);
} kws_edge_state_processor;

/**
 * @brief  Callback functions in Inference state
 * The state machine in Inference mode, performs inference on mfcc output.
 *
 * @param input       - input sample data
 * @param input_shape - shape of input data
 *
 * @return returns the inference status
 */
static int32_t inference_on_mfcc_output(uint8_t* input, uint32_t* input_shape);

/**
 * @brief  Callback functions in Inference state
 * The state machine in Inference mode, switches the mode to STATE_LEARN_SELECT.
 *
 * @param input_type - type of user input identified
 */
static void inference_on_user_input(int input_type);

/**
 * @brief  Callback functions in Learn select state
 * The state machine in Learn select mode, performs selection of label Id.
 *
 * @param input_type - type of user input identified
 */
static void learn_select_on_user_input(int input_type);

/**
 * @brief  Callback functions in Learning state
 * The state machine in Learning mode, performs edge learning.
 *
 * @param input       - input sample data
 * @param input_shape - shape of input data
 *
 * @return int32_t returns SUCCESS
 */
static void learning_on_spectrogram(int spectrogram_index);

/**
 * @brief  Callback functions in Learning state
 * The state machine in Learning mode, changes the mode depending on passed
 * input. if the input is long press on B1, then changes mode to STATE_INFERENCE
 * else if the input is short press on B1 or B2, then changes mode to
 * STATE_LEARN_SELECT
 * @param input_type - type of user input identified
 */
static void learning_on_user_input(int input_type);

static void switch_learning_delayed(struct k_work* work);

static kws_edge_state_processor kws_edge_state[STATE_COUNT] = {
    [STATE_INFERENCE] = {inference_on_mfcc_output, inference_on_user_input},
    [STATE_LEARN_SELECT] = {NULL, learn_select_on_user_input},
    [STATE_LEARNING] = {NULL, learning_on_user_input},
    [STATE_STOPPED] = {NULL, inference_on_user_input},
};

static const uint32_t dims[] = {SPECTROGRAM_COUNT, SPECTROGRAM_RES, 1};

const unsigned char* inputs[] = {kws_inputs};

uint32_t g_num_classes = 0;
uint32_t g_num_neurons_per_class = 1;
uint32_t g_num_edge_learn_classes = 0;
uint32_t g_input_size = 0;
// int32_t akida_output[NUM_CLASSES * NUM_NEURONS_PER_CLASS] = {0};
int32_t* akida_output;
float* akida_output_dq;
uint32_t akd_op_size = 0;
static uint8_t is_el_model = 0;

/*Metadata of the loaded model used for app_info reporting*/
model_meta_t kws_meta;
model_data_meta_t kws_data_meta;

extern "C" void reset_spectrogram_index(void);

static bool kws_model_present = false;

/**
 * @brief Function to switch operation mode of application.
 *
 * @param mode  - mode to be switched to.
 */
static void switch_mode(int mode);

#ifdef CONFIG_AKIDATAG_BOARD
/**
 * @brief Restore LED to its default runtime state based on BLE connectivity.
 *        Used to clear transient states like LEARN_SPEAK_NOW.
 */
static inline void restore_default_led_state(void) {
    led_set_state(is_ble_connected() ? LED_STATE_BLE_CONNECTED : LED_STATE_NORMAL_APP);
}
#endif

// MFCC normalisation scalar — no built-in default. It divides every input
// feature, so it must come from the model metadata (info.yaml). A KWS model
// without a valid mfcc_fs is rejected in update_model_params().
float mfcc_fs = 0.0f;

// KWS class indices — supplied by model metadata (info.yaml), not hardcoded.
// -1 means "not yet configured"; update_model_params() sets them at load time.
static int g_silence_class = -1;
static int g_unknown_class = -1;

// Softmax EMA smoothing and chiming trigger parameters
#define SMOOTHING_ALPHA 0.7f
#define SCORE_THRESHOLD 0.5f
#define CHIMING_THRESHOLD 3

float smoothing_alpha = SMOOTHING_ALPHA;    // EMA factor (0.0-1.0, higher = less smoothing)
float score_threshold = SCORE_THRESHOLD;    // Smoothed softmax score threshold
int chiming_threshold = CHIMING_THRESHOLD;  // Consecutive detections needed to trigger

static float* smoothed_scores = nullptr;
static int* chiming_counters = nullptr;
static float* softmax_scores = nullptr;

// Metrics mode: show confidence and timing details on keyword detection
int metrics_on = 0;

static int check_model_compatibility(uint8_t is_el_model_l, model_meta_t kws_meta) {
    if (is_el_model_l) {
        if (kws_meta.is_edge_learned) {
            LOG_INF(" model is edge learn capable");
        } else {
            LOG_ERR("model in-compatability, FS and model to be updated correctly");
            return -1;
        }
    } else {
        if (kws_meta.is_edge_learned == 0) {
            LOG_INF(" model is not edge learn capable");
        } else {
            LOG_ERR("model in-compatability, FS and model to be updated correctly");
            return -1;
        }
    }
    return SUCCESS;
}

void do_inference(int spectrogram_index) {
    current_spectrogram_index = spectrogram_index;

    /* Learning pipeline: dispatch directly to learning handler with raw
     * float spectrogram access (no uint8 normalization needed here). */
    if (cur_kws_edge_state == STATE_LEARNING) {
        learning_on_spectrogram(spectrogram_index);
        return;
    }

    /* Inference pipeline: normalize spectrogram to uint8 and dispatch. */
    if (kws_edge_state[cur_kws_edge_state].on_mfcc_output) {
        __aligned(32) static uint8_t akida_input[SPECTROGRAM_COUNT][SPECTROGRAM_RES];
        for (int i = 0; i < SPECTROGRAM_COUNT; i++) {
            int idx = (i + spectrogram_index) % SPECTROGRAM_COUNT;
            for (int j = 0; j < SPECTROGRAM_RES; j++) {
                float normalized = ((spectrogram[idx][j] / mfcc_fs) + 1.0f) * 128.0f;
                if (normalized < 0.0f)
                    normalized = 0.0f;
                else if (normalized > 255.0f)
                    normalized = 255.0f;

                akida_input[i][j] = (uint8_t)normalized;
            }
        }

        kws_edge_state[cur_kws_edge_state].on_mfcc_output((uint8_t*)akida_input, (uint32_t*)dims);
    }
}

K_THREAD_STACK_DEFINE(capture_stack, CAPTURE_STACK_SIZE);
K_THREAD_STACK_DEFINE(process_stack, PROCESS_STACK_SIZE);

struct k_thread capture_thread;
struct k_thread process_thread;

k_tid_t capture_tid;
k_tid_t process_tid;

static int start_dmic_audio_proc(void) {
    dmic_init();
    audio_processor_init(SAMPLING_RATE);

    int is_audio_started = audio_processor_start(false, (float*)spectrogram, spectrogram_dims,
                                                 MFCC_SAMPLE_COUNT, do_inference);
    if (is_audio_started == EFAILURE) {
        LOG_ERR("audio_processor not started");
        return EFAILURE;
    }

    capture_tid = k_thread_create(&capture_thread, capture_stack, CAPTURE_STACK_SIZE,
                                  dmic_capture_thread, NULL, NULL, NULL, CAPTURE_PRIORITY, K_USER,
                                  K_FOREVER  // START SUSPENDED
    );

    process_tid = k_thread_create(&process_thread, process_stack, PROCESS_STACK_SIZE,
                                  audio_process_thread, NULL, NULL, NULL, PROCESS_PRIORITY, K_USER,
                                  K_FOREVER  // START SUSPENDED
    );

    k_thread_start(capture_tid);
    k_thread_start(process_tid);

    return 0;
}

/* kws_app: runtime start/stop of the inference pipeline. The heavy init
 * (DMIC configure, MFCC init, thread create) runs once from
 * start_dmic_audio_proc() at boot; these just trigger/untrigger DMIC capture
 * and flip the state gate so BLE DEPLOY_START/STOP and UART "app start/stop"
 * are cheap and quick. */
extern "C" void reset_stale_inference_data(void);
static bool kws_app_running = false;

/* Start the pipeline in the given state. No-op if it already runs. Returns 0,
 * or the error from starting the DMIC. */
static int start_pipeline(uint32_t state) {
    if (kws_app_running) {
        return 0;
    }
    int rc = dmic_start();
    if (rc < 0) {
        LOG_ERR("kws_app: dmic_start failed %d", rc);
        return rc;
    }
    reset_stale_inference_data();
    dmic_reset_dc_state();
    kws_set_edge_state(state);
    kws_app_running = true;
    kws_config_notify_dmic_started();
    LOG_INF("kws_app: started");
    return 0;
}

extern "C" int kws_app_start(void) {
    return start_pipeline(STATE_INFERENCE);
}

extern "C" int kws_app_stop(void) {
    if (!kws_app_running) {
        return 0;
    }
    kws_config_notify_dmic_stopped();
    kws_set_edge_state(STATE_STOPPED);
    stop_dmic();
    kws_app_running = false;
    LOG_INF("kws_app: stopped");
    return 0;
}

extern "C" bool kws_app_is_running(void) {
    return kws_app_running;
}

extern "C" bool kws_app_edge_learning_supported(void) {
    return is_el_model != 0;
}

extern "C" void kws_app_get_state(kws_app_state_t* state) {
    const uint32_t edge_state = cur_kws_edge_state;
    state->inference_running = (edge_state == STATE_INFERENCE);
    state->edge_mode = KWS_EDGE_OFF;
    if (is_el_model && edge_state == STATE_LEARN_SELECT) {
        state->edge_mode = KWS_EDGE_SELECTING;
    } else if (is_el_model && edge_state == STATE_LEARNING) {
        state->edge_mode = KWS_EDGE_LEARNING;
    }

    k_mutex_lock(&learned_weights_lock, K_FOREVER);
    const bool can_learn = is_el_model && saved_learn_weights_ptr;
    state->class_count = can_learn ? g_num_edge_learn_classes : 0;
    state->selected_class = can_learn ? edge_selected_class : 0;
    state->learned_classes =
        can_learn ? saved_learn_weights_ptr->learn_weights_data.label_learnt_val : 0;
    k_mutex_unlock(&learned_weights_lock);
}

/**
 * @brief Initialize the learn weights memory
 *
 * This function initializes the saved_learn_weights structure pointer to valid
 * data and data pointers.
 * @param layer_mem_size size of the layer in terms of bytes
 */
static void init_learn_weights_mem(uint32_t layer_mem_size) {
    saved_learn_weights_ptr->total_saved_learn_weights_size = sizeof(saved_learn_weights);
    saved_learn_weights_ptr->model = edge_model;

    /* store the last layer size information */
    saved_learn_weights_ptr->learn_weights_data.learn_weights_size = layer_mem_size;

    /* initialize learn_weights_buff_ptr to the next location after the
     * structure saved_learn_weights size */
    learn_weights_buff_ptr = (uint8_t*)((uint8_t*)saved_learn_weights_ptr +
                                        saved_learn_weights_ptr->total_saved_learn_weights_size);

    saved_learn_weights_ptr->learn_weights_data.label_learnt_val = 0;
    for (int i = 0; i < saved_learn_weights_ptr->learn_weights_data.learn_weights_size; i++) {
        learn_weights_buff_ptr[i] = 0;
    }
    saved_learn_weights_ptr->total_saved_learn_weights_size +=
        saved_learn_weights_ptr->learn_weights_data.learn_weights_size;
}

static K_WORK_DELAYABLE_DEFINE(switch_delayed_work, switch_learning_delayed);

/* Learning-specific async work items for interrupt-driven augmentation chaining
 */
static void akd_learn_fetch_handler(struct k_work* work);
static K_WORK_DEFINE(akd_learn_fetch_work, akd_learn_fetch_handler);

static void switch_learning_delayed(struct k_work* work) {
    ARG_UNUSED(work);

    if (cur_kws_edge_state == STATE_LEARN_SELECT) {
        kws_set_edge_state(STATE_LEARNING);
        if (is_ble_connected()) {
            learning_started();
        }
        LOG_INF("learn_select -> learning");
        last_learn_ts = time_ms();

        /* Initialize structured learning state */
        memset(&learn_state, 0, sizeof(learn_state));
        learn_state.sub_state = LEARN_SUB_WAITING_FOR_SPEECH;
        learn_state.augmentations_per_utterance = 2 * g_num_neurons_per_class;
        learn_state.waiting_since_ts = time_ms();
        learn_rng_state = (uint32_t)k_uptime_get();
#ifdef CONFIG_AKIDATAG_BOARD
        led_set_state(LED_STATE_LEARN_SPEAK_NOW);
#endif

        /* Use shorter VAD timeout during learning for tighter capture */
        saved_speech_active_time_ms = speech_active_time_ms;
        speech_active_time_ms = LEARN_SPEECH_ACTIVE_TIME_MS;

        /* Start polling for silence timeout */
        k_work_reschedule(&learn_speech_end_work, K_MSEC(LEARN_SPEECH_END_GAP_MS));

        LOG_INF(
            "learn: structured learning for class %d (%d inputs/utterance, %d "
            "utterances)",
            edge_first_class + edge_selected_class, learn_state.augmentations_per_utterance,
            LEARN_NUM_UTTERANCES);
        LOG_INF("learn: say keyword 1/%d", LEARN_NUM_UTTERANCES);
    }
    /* Removed: auto-transition back to learn_select after 5s timeout.
     * The structured learning flow manages its own timeouts via
     * learn_speech_end_work. */
}

/* The transition into learn_select, from inference or from a stopped
 * pipeline, on the system workqueue. From a stopped pipeline it starts the
 * pipeline too, and inference stays off when edge learning ends.
 *
 * It is requested from the BT RX thread. Putting the AKD1500 into learn mode
 * there blocked the GATT write until the chip answered, so it runs here, next
 * to the learning handlers that already drive the chip from this queue.
 *
 * The inference path holds the chip awake only while an utterance is in
 * flight, so between utterances nothing does: without a reference of its own
 * this write lands on a clock-gated chip and never completes. */
static void enter_learn_select_handler(struct k_work* work) {
    ARG_UNUSED(work);

    const uint32_t from = cur_kws_edge_state;
    if (from != STATE_INFERENCE && from != STATE_STOPPED) {
        return;
    }
    AkdWakeScope akd_wake;
    akida_learn_mode(true);
    resume_inference_after_learning = (from == STATE_INFERENCE);
    if (from == STATE_INFERENCE) {
        kws_set_edge_state(STATE_LEARN_SELECT);
    } else if (start_pipeline(STATE_LEARN_SELECT) != 0) {
        akida_learn_mode(false);
        return;
    }
    LOG_INF("%s -> learn_select", from == STATE_INFERENCE ? "inference" : "stopped");
}

static K_WORK_DEFINE(enter_learn_select_work, enter_learn_select_handler);

static void switch_mode(int mode) {
    switch (cur_kws_edge_state) {
        case STATE_INFERENCE:
        case STATE_STOPPED:
            if (STATE_LEARN_SELECT == mode) {
                k_work_submit(&enter_learn_select_work);
            }
            break;
        case STATE_LEARN_SELECT:
            if (STATE_INFERENCE == mode || STATE_STOPPED == mode) {
                k_work_cancel_delayable(&switch_delayed_work);
                akida_learn_mode(false);

                kws_set_edge_state(mode);
            } else if (STATE_LEARNING == mode) {
                akida_learn_mode(true);
                k_work_reschedule(&switch_delayed_work, K_SECONDS(1));
            }
            break;
        case STATE_LEARNING:
            k_work_cancel_delayable(&switch_delayed_work);
            k_work_cancel_delayable(&learn_speech_end_work);
            k_work_cancel(&learn_process_work);
            /* Restore original VAD timeout */
            speech_active_time_ms = saved_speech_active_time_ms;
            akida_learn_mode(false);
            /* kws_set_edge_state() hands the session's wake reference back on the
             * transition itself, which is why both akida_learn_mode() writes sit above
             * it: they still need the chip running. This is one route out of a learning
             * session but not the only one, so the release deliberately lives in the
             * setter rather than here. */
            if (STATE_LEARN_SELECT == mode) {
                kws_set_edge_state(mode);
            } else if (STATE_INFERENCE == mode || STATE_STOPPED == mode) {
                akida_learn_mode(false);
                kws_set_edge_state(mode);
            }
            break;
        default:
            break;
    }
}

/* Leave edge learning: back to inference if it was running as edge learning
 * began, or else stop the pipeline. */
static void leave_edge_learning(void) {
    if (resume_inference_after_learning) {
        switch_mode(STATE_INFERENCE);
    } else {
        switch_mode(STATE_STOPPED);
        kws_app_stop();
    }
    LOG_INF("edge learning off, inference %s",
            resume_inference_after_learning ? "resumed" : "stopped");
}

/* True while edge learning is on, choosing a class or learning one. */
static bool in_edge_learning(void) {
    const uint32_t state = cur_kws_edge_state;
    return state == STATE_LEARN_SELECT || state == STATE_LEARNING;
}

/* End edge learning, if it is on, as turning it off does, keeping what was
 * learned. With a model that cannot learn there is nothing to keep and only
 * the state changes, so leaving is never refused. */
static void end_edge_learning(void) {
    if (!in_edge_learning()) {
        return;
    }
    if (is_el_model) {
        kws_edge_state[cur_kws_edge_state].on_user_input(USER_INPUT_LP(0));
    } else {
        leave_edge_learning();
    }
}

/* A model install replaces the program edge learning runs on, so end edge
 * learning as turning it off does, and wait for its work so that none of it
 * reaches the AKD1500 while the new model is programmed. */
static void end_edge_learning_for_install(void) {
    struct k_work_sync sync;

    k_work_cancel_sync(&enter_learn_select_work, &sync);
    end_edge_learning();
    k_work_cancel_sync(&learn_process_work, &sync);
    k_work_cancel_sync(&akd_learn_fetch_work, &sync);
}

extern "C" int kws_app_set_inference(bool run) {
    if (!in_edge_learning()) {
        return run ? kws_app_start() : kws_app_stop();
    }
    resume_inference_after_learning = run;
    end_edge_learning();
    return 0;
}

static void reset_saved_weights() {
    init_learn_weights_mem(mesh_learn_weights_size);

    akida_learn_mode(true);
    /* save the base weights into base_labels_wts_ptr location  */
    save_weights_from_mesh(base_labels_wts_ptr, mesh_learn_weights_size);

    akida_learn_mode(false);
}

/**
 * @brief Function to update learned weights to mesh.
 *
 */
static void update_weights_to_mesh() {
    /* update the learned weights into the last layer before the inference */
    saved_learn_weights_ptr->learn_weights_data.learn_weights_size =
        akida_update_learn_weights((uint32_t*)learn_weights_buff_ptr,
                                   saved_learn_weights_ptr->learn_weights_data.learn_weights_size);
    if (saved_learn_weights_ptr->learn_weights_data.learn_weights_size !=
        (int32_t)akida_learn_mem_size()) {
        LOG_ERR(
            " there is an issue for the learned class, as weights are not "
            "stored properly in Akida Neuron Fabric");
        /* as there is an error, initialize the memory again */
        init_learn_weights_mem(mesh_learn_weights_size);
    }
}

/* True when the stored weights just read, `read` bytes of the `size` expected,
 * are whole, undamaged and were learned on the model being set up. */
static bool stored_weights_fit_model(ssize_t read, uint32_t size) {
    const saved_learn_weights* stored = saved_learn_weights_ptr;
    return read == (ssize_t)size && stored->total_saved_learn_weights_size == size &&
           stored->crc == crc32_ieee((const uint8_t*)stored + 4, size - 4) &&
           stored->model.info_crc == edge_model.info_crc &&
           stored->model.data_crc == edge_model.data_crc;
}

/* Load the learned weights stored in flash and apply them, if they were learned
 * on the model being set up. Weights learned on another model, damaged ones and
 * ones stored without a model are deleted. Returns true when weights were
 * loaded. */
static bool read_learn_weights_from_flash(void) {
    /* Nothing learned yet is a normal state, and fs_open() would log it as an error. */
    struct fs_dirent entry;
    if (fs_stat(LEARN_WEIGHTS_FILE_NAME, &entry) == -ENOENT) {
        LOG_INF("No saved learn weights");
        return false;
    }

    const uint32_t size = saved_learn_weights_ptr->total_saved_learn_weights_size;
    struct fs_file_t file;
    fs_file_t_init(&file);

    const int ret = fs_open(&file, LEARN_WEIGHTS_FILE_NAME, FS_O_READ);
    if (ret != 0) {
        LOG_ERR("read_learn_weights_from_flash: saved learn weights file open failed (%d)", ret);
        return false;
    }
    const ssize_t read = fs_read(&file, (uint8_t*)saved_learn_weights_ptr, size);
    fs_close(&file);

    if (!stored_weights_fit_model(read, size)) {
        LOG_WRN("stored learned weights do not belong to this model, deleting them");
        fs_unlink(LEARN_WEIGHTS_FILE_NAME);
        reset_saved_weights();
        return false;
    }
    LOG_INF("%d bytes are read from flash (learn weights) to saved_learn_weights_ptr location ",
            (int)read);
    if (saved_learn_weights_ptr->learn_weights_data.label_learnt_val) {
        update_weights_to_mesh();
    }
    return true;
}

/* Take the edge learning classes from `model`, the model just programmed, size
 * the learned weights buffers for it and apply the weights and labels stored
 * earlier, if flash holds some learned on this same model. Returns SUCCESS, or
 * -EFAILURE when the model's class count is unusable or the buffers cannot be
 * allocated. */
static int setup_edge_learning(model_identity model) {
    if (g_num_edge_learn_classes == 0 || g_num_edge_learn_classes > KWS_EDGE_MAX_CLASSES ||
        g_num_edge_learn_classes > g_num_classes) {
        LOG_ERR("edge learning needs 1 to %d of the model's %u classes, not %u",
                KWS_EDGE_MAX_CLASSES, g_num_classes, g_num_edge_learn_classes);
        return -EFAILURE;
    }
    edge_first_class = g_num_classes - g_num_edge_learn_classes;
    edge_selected_class = 0;
    edge_model = model;

    mesh_learn_weights_size = akida_learn_mem_size();

    LOG_INF("mesh_learn_weights_size = %" PRIu32, mesh_learn_weights_size);

    k_mutex_lock(&learned_weights_lock, K_FOREVER);
    // Free any prior allocation to avoid memory leak on re-init
    if (saved_learn_weights_ptr) {
        delete[] reinterpret_cast<uint8_t*>(saved_learn_weights_ptr);
        saved_learn_weights_ptr = NULL;
        learn_weights_buff_ptr = NULL;
    }
    if (base_labels_wts_ptr) {
        delete[] base_labels_wts_ptr;
        base_labels_wts_ptr = NULL;
    }

    // allocating memory for structure (this will hold crc, size etc ) + learn
    // weights data together to place them in contiguous locations
    saved_learn_weights_ptr = reinterpret_cast<saved_learn_weights*>(
        new uint8_t[sizeof(saved_learn_weights) + mesh_learn_weights_size]());

    base_labels_wts_ptr = new uint8_t[mesh_learn_weights_size];
    k_mutex_unlock(&learned_weights_lock);

    if ((saved_learn_weights_ptr == NULL) || (base_labels_wts_ptr == NULL)) {
        LOG_ERR(
            "dynamic memory allocation failed for weights data and hence "
            "application is not running ");
        return -EFAILURE;
    }
    // initialize the learn_weights_mem structure
    reset_saved_weights();

    kws_edge_labels_init(edge_first_class, g_num_edge_learn_classes,
                         read_learn_weights_from_flash());
    return SUCCESS;
}

/* Prepare `model`, the model just programmed, and, the first time a model is
 * programmed, start the inference pipeline. Runs on every model install, at
 * boot and over BLE, so an edge learning model installed after another model
 * is set up too. A model whose edge learning cannot be set up still runs
 * inference, and reports that it cannot learn. */
static void initiate_kws_inference(uint8_t is_el_model_l, model_identity model) {
    if (is_el_model_l && setup_edge_learning(model) != SUCCESS) {
        is_el_model = 0;
    }
    kws_state_report();
    if (is_kws_inference_started) {
        return;
    }

    kws_set_edge_state(STATE_INFERENCE);
    /* adding additional 1200ms to last_trigger_time_ms to increase the debouce
     * time at during the initialization to suppress any noise from dmic */
    last_trigger_time_ms = time_ms() + 1200ULL;
    start_dmic_audio_proc();
    kws_config_notify_dmic_started();
    kws_app_running = true;
    is_kws_inference_started = true;
}
/* Defined later in this file; forward-declared so update_model_params() can
 * apply the inference mode carried in the model metadata. */
void akida_init(int mode);

static int update_model_params(model_meta_t kws_meta) {
    g_input_size = kws_meta.input_shape[0] * kws_meta.input_shape[1] * kws_meta.input_shape[2];
    g_num_classes = kws_meta.output_shape[0] * kws_meta.output_shape[1] * kws_meta.output_shape[2];

    LOG_INF("kws_meta.num_edge_classes %x ", kws_meta.num_edge_classes);
    g_num_neurons_per_class = (kws_meta.num_edge_classes & 0xFFFF0000) >> 16;
    if (g_num_neurons_per_class == 0) {
        g_num_neurons_per_class = 1;
    }

    g_num_classes = g_num_classes / g_num_neurons_per_class;
    g_num_edge_learn_classes = (kws_meta.num_edge_classes & 0xFFFF);

    LOG_INF(
        "kws_meta.input_shape[0] %d, kws_meta.input_shape[1] %d, "
        "kws_meta.input_shape[2] %d",
        kws_meta.input_shape[0], kws_meta.input_shape[1], kws_meta.input_shape[2]);

    LOG_INF(
        "kws_meta.output_shape[0] %d, kws_meta.output_shape[1] %d, "
        "kws_meta.output_shape[2] %d",
        kws_meta.output_shape[0], kws_meta.output_shape[1], kws_meta.output_shape[2]);

    LOG_INF(
        "g_input_size %d, g_num_classes %d, g_num_neurons_per_class %d, "
        "g_num_edge_learn_classes %d ",
        g_input_size, g_num_classes, g_num_neurons_per_class, g_num_edge_learn_classes);

    delete[] akida_output;
    akida_output = new (std::nothrow) int32_t[g_num_classes * g_num_neurons_per_class];
    delete[] akida_output_dq;
    akida_output_dq = new (std::nothrow) float[g_num_classes * g_num_neurons_per_class];
    akd_op_size = sizeof(int32_t) * g_num_classes * g_num_neurons_per_class;

    delete[] smoothed_scores;
    smoothed_scores = new (std::nothrow) float[g_num_classes]();
    delete[] chiming_counters;
    chiming_counters = new (std::nothrow) int[g_num_classes]();
    delete[] softmax_scores;
    softmax_scores = new (std::nothrow) float[g_num_classes]();

    if (akida_output == nullptr || akida_output_dq == nullptr || smoothed_scores == nullptr ||
        chiming_counters == nullptr || softmax_scores == nullptr) {
        LOG_ERR("update_model_params: buffer allocation failed for %u classes", g_num_classes);
        return -EFAILURE;
    }

    /* mfcc_fs is mandatory: it divides every input feature, so a missing/zero
     * value (model uploaded without mfcc_fs in info.yaml) would produce garbage
     * inference. Reject such a model instead of guessing a default. */
    if (kws_meta.mfcc_fs_bits == 0) {
        LOG_ERR(
            "KWS model metadata missing mfcc_fs — refusing to run. "
            "Regenerate the model with mfcc_fs in info.yaml.");
        return -EFAILURE;
    }
    memcpy(&mfcc_fs, &kws_meta.mfcc_fs_bits, sizeof(float));

    g_silence_class = (int)kws_meta.silence_class;
    g_unknown_class = (int)kws_meta.unknown_class;

    /* Apply the inference mode carried in the model metadata (info.yaml).
     * akida_init() sets kws_api_selection and manages the async thread/IRQ, so
     * the inference path and `kws_mode_get` stay consistent. A manual
     * `kws_mode sync|async` still overrides this at runtime. */
    uint32_t requested_mode = kws_meta.inference_mode; /* 0=sync, 1=async */
#ifndef CONFIG_AKIDATAG_BOARD
    if (requested_mode == DEFAULT_API_SELECTION_ASYNC) {
        LOG_WRN(
            "info.yaml requests ASYNC but this board only supports SYNC; "
            "falling back to SYNC");
        requested_mode = DEFAULT_API_SELECTION_SYNC;
    }
#endif
    akida_init((int)requested_mode);
    LOG_INF("Inference mode from metadata: %s",
            requested_mode == DEFAULT_API_SELECTION_ASYNC ? "ASYNC" : "SYNC");

    return SUCCESS;
}

static void kws_post_processing(uint32_t dma_time, uint32_t inf_time);

volatile uint32_t inference_start_dma_ts = 0;
volatile uint64_t inference_start_ts = 0;
#ifdef CONFIG_AKIDATAG_BOARD
/* Returns true when the system is actively learning (called from ISR context)
 */

bool akd_in_learning(void) {
    return cur_kws_edge_state == STATE_LEARNING;
}

/* Submits the learning fetch work item (called from ISR via gpio.c) */

void schedule_akd_learning_wq(void) {
    k_work_submit(&akd_learn_fetch_work);
}

/* Set by akida_init() to ask akd_async_thread to leave its loop. See the
 * teardown in akida_init() for why it is asked rather than aborted. */
static volatile bool akd_async_stop_requested;

static void akd_async_thread(void* a, void* b, void* c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    while (!akd_async_stop_requested) {
        int ret = akd_async_sem_take(K_SECONDS(5));

        if (akd_async_stop_requested) {
            break;
        }

        if (ret == -EAGAIN) {
            akd_async_wake_reap_stranded();
            continue;
        }

        uint64_t fetch_start_ts = time_ms();
        if (-EFAILURE != akida_fetch((uint8_t*)akida_output_dq, akd_op_size, true)) {
            uint64_t fetch_end_ts = time_ms();
            uint32_t fetch_time = (uint32_t)(fetch_end_ts - fetch_start_ts);
            if (verbose_on) {
                LOG_INF("fetch: done (cpu=%ums)", fetch_time);
            }
            /* Clock counter is in Akida cycles; convert to us like the sync path. */
            uint32_t inference_dma_ts =
                (akida_get_clock_counter() - inference_start_dma_ts) / AKIDA_FREQUENCY_MHZ;
            uint32_t inference_time = fetch_end_ts - inference_start_ts;
            kws_post_processing(inference_dma_ts, inference_time);
        } else {
            LOG_ERR("Fetch returned EFAILURE or Error");
        }
        akd_async_wake_give(); /* the inference is done with the chip */
    }
}
#endif

/**
 * @brief Initialize Akida API mode (Sync / Async)
 *
 * This function configures the Akida execution mode based on the selected mode
 * and board configuration.
 *
 * Behavior:
 * - On CONFIG_AKIDATAG_BOARD:
 *   - Supports both Sync and Async modes.
 *   - If Async mode is selected:
 *       - Enables GPIO interrupt (used for async triggering).
 *       - Creates a dedicated thread for async result processing.
 *   - If Sync mode is selected:
 *       - Disables GPIO interrupt.
 *       - Runs in blocking/synchronous mode.
 *   - If an async thread is already running, it is safely stopped before
 * switching modes.
 *
 * - On non-AkidaTag boards:
 *   - Only Sync mode is supported.
 *   - Async mode is not allowed and is ignored.
 *
 * @param mode
 *   - DEFAULT_API_SELECTION_ASYNC : Enables async mode (interrupt +
 * thread-based processing)
 *   - DEFAULT_API_SELECTION_SYNC  : Enables sync mode (blocking execution)
 */
void akida_init(int mode) {
#ifdef CONFIG_AKIDATAG_BOARD

    /* Stop existing async thread if running.
     *
     * Asked to leave its loop rather than aborted where it stands: it holds
     * akd_wake_owner_lock across every akd_wake_put(), and Zephyr does not
     * release a mutex owned by an aborted thread, so an abort landing inside one
     * of those critical sections would wedge the lock permanently and every later
     * take - audio, learning, shell - would block on it forever. Letting it reach
     * the top of its loop guarantees it owns nothing when it exits. The
     * semaphore give is what breaks it out of its 5 s wait immediately, so this
     * costs no extra latency on the model-update path that calls akida_init().
     */
    if (akd_async_tid != NULL) {
        /* Silence the completion interrupt first: it is the other producer of
         * akd_async_sem, and a token it posts after the reset below would be
         * inherited by the replacement thread just the same. Re-enabled below for
         * async mode; akd_irq_enable/disable are idempotent. */
        akd_irq_disable();
        akd_async_stop_requested = true;
        akd_async_sem_give();
        if (k_thread_join(akd_async_tid, K_SECONDS(2)) != 0) {
            LOG_ERR(
                "async thread did not exit; aborting it (akd_wake_owner_lock may "
                "be left held)");
            k_thread_abort(akd_async_tid);
        }
        akd_async_tid = NULL;
        akd_async_stop_requested = false;
        /* Only now is the thread definitively gone, so nothing can retire what it
         * still owned. Reclaiming before the join would race its own
         * akd_async_wake_give(). */
        akd_async_wake_reclaim_all();
        /* The give above is only consumed if the thread was actually waiting on it,
         * and the semaphore's count outlives the thread. Reset so a newly created
         * async thread starts with no inherited token: otherwise its first take
         * returns immediately and it fetches against an empty queue, contending for
         * the AKD1500 SPI bus with whatever the caller is about to program. */
        akd_async_sem_reset();
        LOG_INF("Stopped existing async thread");
    }

    if (mode == DEFAULT_API_SELECTION_ASYNC) {
        akd_irq_enable();
        kws_api_selection = DEFAULT_API_SELECTION_ASYNC;

        akd_async_tid =
            k_thread_create(&akd_async_thread_data, akd_async_stack, AKD_ASYNC_STACK_SIZE,
                            akd_async_thread, NULL, NULL, NULL, AKD_ASYNC_PRIORITY, 0, K_NO_WAIT);

        k_thread_name_set(akd_async_tid, "akd_async");

        LOG_INF("Akida Async is initialized");
    } else {
        akd_irq_disable();
        kws_api_selection = DEFAULT_API_SELECTION_SYNC;
        LOG_INF("Akida Sync is initialized");
    }

#else
    /* Non-AkidaTag boards: only sync supported */
    kws_api_selection = DEFAULT_API_SELECTION_SYNC;

    LOG_INF("Akida Sync is initialized");
    LOG_INF("Note: Async mode is not supported on this board configuration");

#endif
}

extern "C" int kws_app_init(void) {
#ifdef CONFIG_AKIDATAG_BOARD
    akida_init(DEFAULT_API_SELECTION_ASYNC);
#else
    akida_init(DEFAULT_API_SELECTION_SYNC);
#endif
    /* Load model metadata from LittleFS (written there by a previous BLE upload).
     * The metadata contains the flash address and program_info binary so we do
     * not need to rely on compile-time flash_offsets[] or hardcoded program_info
     * arrays.
     *
     * Boot validation sequence:
     *   1. Read header only (no model_transfer_buffer usage) to get flash_address.
     *   2. Load model_data meta (3rd file): CRC, first 4 bytes, length, name.
     *   3. Validate model_name against expected slot (whitelist check).
     *   4. Full SPI flash CRC validation (overwrites model_transfer_buffer).
     *   5. Reload full meta + program_info into model_transfer_buffer.
     *   6. Program Akida.
     */

    /* Step 1: read header struct only to get flash_address */
    int hdr_ret = file_transfer_read_meta_hdr_only(0, &kws_meta);
    if (hdr_ret == 1) {
        LOG_INF("No stored model, waiting for a model upload");
        return -1;
    }
    if (hdr_ret != 0) {
        LOG_ERR("Metadata header unavailable (err %d)", hdr_ret);
        return -1;
    }
    uint32_t kws_flash_addr = kws_meta.flash_address;

    /* Step 3: validate model name from the header (model_meta_t.model_name) */
    if (file_transfer_check_model_name(0, kws_meta.model_name) != 0) {
        LOG_ERR("Model name mismatch: stored='%s', expected for slot 1='kws'", kws_meta.model_name);
        kws_model_present = false;
        return -1;
    }
    LOG_INF("Model name: stored='%s', ", kws_meta.model_name);
    /* Step 2&4: load data meta and validate flash contents */
    int dm_ret = file_transfer_load_data_meta(0, &kws_data_meta);
    if (dm_ret == 0) {
        /* Step 4: full SPI flash CRC validation. Routing is not set here: the
         * validation reads through spi_flash_read_helper_func(), whose FlashClaim
         * routes the S2M feedthrough and holds a wake reference per chunk. */
        int val_ret = file_transfer_validate_flash_data(kws_flash_addr, &kws_data_meta);
        if (val_ret != 0) {
            LOG_ERR("Model data validation FAILED will not program Akida");
            kws_model_present = false;
            return -1;
        }
    } else {
        LOG_ERR("model_data file is not present and returning");
        return -1;
    }

    /* Step 5: reload full meta + program_info into model_transfer_buffer.
     * This is necessary because file_transfer_validate_flash_data() may have
     * overwritten model_transfer_buffer during the CRC read loop. */
    int meta_ret = file_transfer_load_meta(0, &kws_meta);
    if (meta_ret != 0) {
        LOG_ERR("Metadata reload failed (err %d)", meta_ret);
        return -1;
    }

    /* Step 6: program Akida */
    LOG_INF("Model data found at 0x%08X", kws_flash_addr);
    akida_toggle_clock_counter(true);
    LOG_INF("Programming model info into AKD1500");

    /* Use the CONFIG-DMA counter for programming (the HRC/event counter read by
     * akida_get_clock_counter() is idle during programming -> would show 0).
     * Read the absolute value after programming: it latches this model's
     * config-DMA cycle count (~2.1M), Akida-internal / host-clock-independent. */
    uint64_t start_time = time_ms();

    akida_program_flash(model_transfer_buffer, (int)kws_meta.info_data_len, kws_meta.flash_address,
                        &is_el_model);

    uint32_t prog_time = (uint32_t)(time_ms() - start_time);
    uint32_t delta_cycle = akida_get_config_clock_counter();
    uint32_t dma_time = delta_cycle / AKIDA_FREQUENCY_MHZ;
    LOG_INF("Model program: %u config-dma cycles, %u us dma, %u ms cpu (SPI %u Hz)", delta_cycle,
            dma_time, prog_time, akd_spi_get_frequency());

    akida_batch_size(1, true);
    kws_model_present = true;
    if (update_model_params(kws_meta) != SUCCESS) {
        kws_model_present = false;
        return -1;
    }

    if (check_model_compatibility(is_el_model, kws_meta) != SUCCESS) {
        return -1;
    }

    initiate_kws_inference(is_el_model, {kws_meta.model_info_hdr_crc32, kws_data_meta.data_crc32});

    LOG_INF("data to check : model_size %d, class %d ",
            kws_meta.info_data_len + kws_data_meta.data_length, g_num_classes);
    return 0;
}

#define DEBOUNCE_COOLDOWN_MS 300  // Cooldown period after a trigger (changed from 1000ms)

uint32_t kws_debounce_time = DEBOUNCE_COOLDOWN_MS;
bool feature_buff_full = false;

extern "C" void reset_stale_inference_data(void) {
    /* During learning, skip the spectrogram reset — learning has its own
     * capture buffer and the spectrogram is still needed for ongoing capture. */
    if (cur_kws_edge_state != STATE_LEARNING) {
        reset_kws_spectrogram();
    }
    memset(smoothed_scores, 0, g_num_classes * sizeof(float));
    memset(chiming_counters, 0, g_num_classes * sizeof(int));
    if (verbose_on) {
        LOG_INF("reset: clearing stale inference data");
    }
    return;
}

extern "C" uint8_t is_kws_debounce_complete(void) {
    uint8_t is_debounce = 0;
    /* DEBOUNCING (Preventing multiple rapid triggers)*/
    if ((uint64_t)(time_ms()) > last_trigger_time_ms + kws_debounce_time)
        is_debounce = 1;

    return is_debounce;
}

extern "C" void set_feature_buff_full(void) {
    feature_buff_full = 1;
}

extern "C" uint8_t is_feature_buff_full(void) {
    return feature_buff_full;
}

static void reset_kws_spectrogram(void) {
    memset(spectrogram, 0, sizeof(spectrogram));
    // feature_buff_full = false;
    reset_spectrogram_index();
}

/* Name of a detected class: an edge learning class's label, else its keyword
 * from the tag list, or "?" past the end of the list. The result may point to
 * label, which receives the edge learning label. */
static const char* class_name(int class_id, char label[KWS_EDGE_LABEL_SIZE]) {
    if (is_el_model && class_id >= (int)edge_first_class) {
        kws_edge_label_get(class_id - edge_first_class, label);
        return label;
    }
    return (class_id >= 0 && class_id < kws_new_tags_count) ? kws_new_tags[class_id] : "?";
}

static void kws_post_processing(uint32_t dma_time, uint32_t inf_time) {
    // Step 1: Per-class max pooling from dequantized output
    int num_cls_capped = (int)g_num_classes;
    compute_per_class_max(akida_output_dq, num_cls_capped, (int)g_num_neurons_per_class,
                          softmax_scores);

    // Find argmax before softmax (monotonic — result is the same after)
    int found = 0;
    for (int c = 1; c < num_cls_capped; c++) {
        if (softmax_scores[c] > softmax_scores[found]) {
            found = c;
        }
    }

    // Step 2: Softmax over per-class max values
    softmax(softmax_scores, (uint32_t)num_cls_capped);

    // Step 3: EMA smoothing of softmax scores
    for (int c = 0; c < num_cls_capped; c++) {
        smoothed_scores[c] =
            smoothing_alpha * softmax_scores[c] + (1.0f - smoothing_alpha) * smoothed_scores[c];
    }

    // Step 4: Update chiming counters for keyword classes
    // (skip silence and unknown classes)
    int triggered_class = -1;
    float triggered_score = 0.0f;
    for (int c = 0; c < num_cls_capped; c++) {
        if (c == g_silence_class || c == g_unknown_class) {
            continue;
        }
        /* Uniform detection threshold for all classes (base and edge-learned),
         * runtime-tunable via `app score`. */
        if (smoothed_scores[c] >= score_threshold) {
            chiming_counters[c]++;
        } else {
            chiming_counters[c] = 0;
        }
        // Check if this class has reached the chiming threshold
        if (chiming_counters[c] >= chiming_threshold) {
            if (triggered_class == -1 || smoothed_scores[c] > triggered_score) {
                triggered_class = c;
                triggered_score = smoothed_scores[c];
            }
        }
    }

    if (verbose_on) {
        LOG_INF(
            "scores: argmax=%d (%s) softmax=%.2f smoothed=%.2f "
            "chiming=%d/%d",
            found, (found < kws_new_tags_count) ? kws_new_tags[found] : "?", softmax_scores[found],
            smoothed_scores[found], (found < num_cls_capped) ? chiming_counters[found] : 0,
            chiming_threshold);
    }

    // Step 5: Trigger if chiming threshold reached
    if (triggered_class >= 0) {
        char label[KWS_EDGE_LABEL_SIZE];
        const char* name = class_name(triggered_class, label);
        if (verbose_on) {
            LOG_INF("trigger: keyword=%s chiming=%d/%d", name, chiming_counters[triggered_class],
                    chiming_threshold);
        }
        current_class = triggered_class;
        float confidence = smoothed_scores[triggered_class];

        LOG_INF("Keyword Detected: %s", name);
        if (metrics_on) {
            LOG_INF(
                "  confidence=%.1f%% smoothed=%.1f%% chiming=%d cpu=%ums "
                "dma=%uus",
                confidence * 100.0f, triggered_score * 100.0f, chiming_counters[triggered_class],
                inf_time, dma_time);
#ifdef CONFIG_AKIDATAG_BOARD
            current_sense_reading_t pwr;
            current_sense_get_latest(&pwr);
            LOG_INF("  power: 1V8=%.1fmW 0V8=%.1fmW", (double)pwr.power_mw[CURRENT_RAIL_1V8],
                    (double)pwr.power_mw[CURRENT_RAIL_0V8]);
#endif
        }
        /* KWS data is sent only when BLE is connected and the KWS application
         * is deployed */
        if (is_ble_connected() && event_flag) {
            send_event(CMD_DEPLOY_START, name, confidence * 100.0f);
        }
        last_trigger_time_ms = time_ms();
#ifdef CONFIG_AKIDATAG_BOARD
        led_set_state(LED_STATE_KEYWORD_TRIGGERED);
        k_sem_give(&led_sem);
#endif
        reset_stale_inference_data();
    }
    return;
}

static int32_t inference_on_mfcc_output(uint8_t* input, uint32_t* input_shape) {
    int ret = 0;

    if (kws_api_selection == DEFAULT_API_SELECTION_SYNC) {
        akd_wake_get(); /* wake for inference */
        inference_start_ts = time_ms();
        uint32_t s_dma_cycls = akida_get_clock_counter();

        int num_outputs = g_num_classes * g_num_neurons_per_class;
        int pred_ret =
            akida_predict(input, input_shape, akida_output_dq, num_outputs * (int)sizeof(float));
        if (pred_ret == SUCCESS) {
            uint32_t inf_time = time_ms() - inference_start_ts;
            uint32_t delta_cycle = akida_get_clock_counter() - s_dma_cycls;
            uint32_t dma_time = delta_cycle / AKIDA_FREQUENCY_MHZ;
            if (verbose_on) {
                LOG_INF("inference: done (cpu=%ums dma=%uus)", inf_time, dma_time);
            }
            kws_post_processing(dma_time, inf_time);
        } else {
            LOG_ERR("akida_predict failed");
            reset_stale_inference_data();
        }
        akd_wake_put(); /* done with the chip */
    } else {
        /* Taken once, outside the retry loop, and handed back by akd_async_thread
         * after the matching fetch. A retried enqueue must not take a second. */
        akd_async_wake_take();
        uint64_t start_time = time_ms();
        do {
            inference_start_ts = time_ms();
            inference_start_dma_ts = akida_get_clock_counter();
            ret = akida_enqueue(input, input_shape, NULL);
            uint32_t enq_time = (uint32_t)(time_ms() - inference_start_ts);
            if (verbose_on) {
                LOG_INF("enqueue: done (cpu=%ums)", enq_time);
            }
            {
                // uint32_t power_tmp;
                /* clear , accumulated power before enqueue */
                // capture_power(true, &power_tmp, &power_tmp);
            }
            // Check timeout
            if ((time_ms() - start_time) > ENQUEUE_TIMEOUT_MS) {
                LOG_ERR("akida_enqueue timeout after %d ms", ENQUEUE_TIMEOUT_MS);
                if (ret) {
                    /* Nothing was accepted, so no completion interrupt is coming for it.
                     * Hand a reference back now rather than leaving it for the timeout
                     * path, which would make the chip wait out a full deadline first. */
                    akd_async_wake_give();
                }
                ret = EFAILURE;
                learn_utterance_complete();  // graceful abort
                break;
            }
        } while (ret);
    }
    return ret;
}

static void inference_on_user_input(int input_type) {
    switch (input_type) {
        case USER_INPUT_LP(0):
            switch_mode(STATE_LEARN_SELECT);
            break;
        default:
            LOG_INF(" wrong input");
            break;
    }
}

/**
 * @brief Function to save learned weights to flash.
 *
 */
static void save_weights_to_flash() {
    /* compute the CRC before storing into flash */
    uint32_t cur_ts = k_cycle_get_32();

    saved_learn_weights_ptr->crc =
        crc32_ieee((uint8_t*)saved_learn_weights_ptr + 4,
                   (saved_learn_weights_ptr->total_saved_learn_weights_size - 4));
    if (verbose_on) {
        LOG_INF(" the computed CRC = %x", saved_learn_weights_ptr->crc);
    }
    /* save the learned weights into flash */

    struct fs_file_t file;
    fs_file_t_init(&file);

    int rc = fs_open(&file, LEARN_WEIGHTS_FILE_NAME, FS_O_CREATE | FS_O_WRITE);
    if (rc == 0) {
        fs_write(&file, (uint8_t*)saved_learn_weights_ptr,
                 saved_learn_weights_ptr->total_saved_learn_weights_size);
        fs_close(&file);

        LOG_INF(
            "%d learned weight bytes are programmed to flash at "
            "LEARN_WEIGHTS_FILE_NAME",
            saved_learn_weights_ptr->total_saved_learn_weights_size);
    } else {
        LOG_ERR("save_weights_to_flash: fail open failed ");
    }
    uint32_t flash_ts = (uint32_t)(k_cycle_get_32() - cur_ts);
    uint64_t duration_us = k_cyc_to_us_floor64(flash_ts);
    if (verbose_on) {
        LOG_INF("Duration = %" PRIu64 " us", duration_us);
    }
}

/**
 * @brief Resets the learn weights memory
 *
 * This function update the saved_learn_weights with base_labels_wts_ptr and
 * corrupts the learn weights file in flash
 * @param lbl_wts - holds the base class weights
 */

static void reset_learned_weights(uint8_t* lbl_wts) {
    /* reset learn_weights_size and label_learnt_val and CRC to 0 */
    /* once the contents are reset, then stay in the same state, so that user can
     * do the learning */
    saved_learn_weights_ptr->learn_weights_data.label_learnt_val = 0;
    for (int i = 0; i < saved_learn_weights_ptr->learn_weights_data.learn_weights_size; i++) {
        learn_weights_buff_ptr[i] = lbl_wts[i];
    }
    saved_learn_weights_ptr->crc = 0;

    /* storing only 4 bytes without computing CRC, upon next reboot, the CRC check
     * will
     * fail and message will be displayed for the user to relearn the classes */
    struct fs_file_t file;
    fs_file_t_init(&file);

    int rc = fs_open(&file, LEARN_WEIGHTS_FILE_NAME, FS_O_CREATE | FS_O_WRITE);
    if (rc == 0) {
        fs_write(&file, (uint8_t*)saved_learn_weights_ptr, 4);
        fs_close(&file);
    }
    /* reset weights in model also */
    update_weights_to_mesh();
    kws_edge_labels_reset();
    LOG_INF("learn weights content in Flash have been reset");
}

static void learn_select_on_user_input(int input_type) {
    LOG_INF("learn_select_on_user_input");
    /* Nothing holds the AKD1500 awake in learn_select: inference is gated off
     * and no learning session has taken its reference yet. Leaving learn mode
     * and resetting the learned weights both write to the chip, so hold a
     * reference across the handler, as learning_on_user_input() does. */
    AkdWakeScope akd_wake;
    switch (input_type) {
        case USER_INPUT_LP(0):
            leave_edge_learning();
            /* save the weights to flash only when labels are learnt and edge learning
             * ends */
            if (saved_learn_weights_ptr->learn_weights_data.label_learnt_val) {
                LOG_INF("Weights saved from MEM->FLASH");
                save_weights_to_flash();
            }
            break;
        case USER_INPUT_SP(0):
            switch_mode(STATE_LEARNING);
            break;
        case USER_INPUT_SP(1):
            edge_selected_class = (edge_selected_class + 1) % g_num_edge_learn_classes;
            LOG_INF("class ID selected is %u", edge_first_class + edge_selected_class);
            break;
        case USER_INPUT_LP(1):
            reset_learned_weights(base_labels_wts_ptr);
            break;
        default:
            LOG_INF("input_type default");
            break;
    }
}

/*---------------------------------------------------------------------------
 * Structured Edge Learning - Augmented Input Generation
 *---------------------------------------------------------------------------*/

/**
 * @brief Generate a single augmented 49x10 uint8 input from captured MFCC
 * frames.
 *
 * Applies time-shifting (unique position per index) and one of 8 augmentation
 * types, cycled via (aug_index % LEARN_NUM_AUG_TYPES).
 *
 * @param captured      Float MFCC frames captured during utterance
 * @param keyword_len   Number of frames in the captured keyword
 * @param aug_index     Augmentation index (0..augmentations_per_utterance-1)
 * @param num_augs      Total augmentations per utterance
 * @param output        Output buffer [SPECTROGRAM_COUNT][SPECTROGRAM_RES]
 */
static void generate_augmented_input(float captured[][SPECTROGRAM_RES], int keyword_len,
                                     int aug_index, int num_augs,
                                     uint8_t output[SPECTROGRAM_COUNT][SPECTROGRAM_RES]) {
    int available_padding = SPECTROGRAM_COUNT - keyword_len;
    if (available_padding < 0)
        available_padding = 0;

    /* --- Time shift: spread keyword across all positions evenly --- */
    int target_start;
    if (num_augs <= 1 || available_padding == 0)
        target_start = available_padding / 2;
    else
        target_start = (aug_index * available_padding) / (num_augs - 1);

    /* Clamp at zero last: for a keyword longer than the window the upper bound
     * is negative, and the copy below keeps its first SPECTROGRAM_COUNT frames. */
    if (target_start + keyword_len > SPECTROGRAM_COUNT)
        target_start = SPECTROGRAM_COUNT - keyword_len;
    if (target_start < 0)
        target_start = 0;

    /* --- Determine augmentation type (cycle through 8 types) --- */
    int aug_type = aug_index % LEARN_NUM_AUG_TYPES;

    /* Augmentation parameters */
    float gain = 1.0f;
    float bg_noise_scale = 0.0f; /* background noise across whole window */
    int freq_mask_bin = -1;
    bool do_time_stretch = false;
    bool do_time_compress = false;
    int stretch_pos = -1;
    int compress_pos = -1;

    switch (aug_type) {
        case 0: /* Clean - no augmentation */
            break;
        case 1: /* Background noise across entire window */
            bg_noise_scale = 0.03f + learn_rand_float() * 0.05f; /* 3-8% */
            break;
        case 2:                                        /* Gain scaling */
            gain = 0.75f + learn_rand_float() * 0.50f; /* 0.75 - 1.25 */
            break;
        case 3:                                                  /* Background noise + gain */
            bg_noise_scale = 0.02f + learn_rand_float() * 0.03f; /* 2-5% */
            gain = 0.80f + learn_rand_float() * 0.40f;           /* 0.8 - 1.2 */
            break;
        case 4: /* Slight time-stretch (duplicate 1-2 frames) */
            do_time_stretch = true;
            stretch_pos = (int)(learn_rand_float() * (keyword_len - 1));
            break;
        case 5: /* Slight time-compress (skip 1-2 frames) */
            do_time_compress = true;
            if (keyword_len > LEARN_MIN_KEYWORD_FRAMES + 2)
                compress_pos = 1 + (int)(learn_rand_float() * (keyword_len - 2));
            break;
        case 6: /* Frequency masking (1 random MFCC bin) */
            freq_mask_bin = (int)(learn_rand_float() * (SPECTROGRAM_RES - 1));
            break;
        case 7: /* Heavy combined: bg noise + gain + freq mask */
            bg_noise_scale = 0.02f + learn_rand_float() * 0.02f; /* 2-4% */
            gain = 0.85f + learn_rand_float() * 0.30f;           /* 0.85 - 1.15 */
            freq_mask_bin = (int)(learn_rand_float() * (SPECTROGRAM_RES - 1));
            break;
    }

    /* --- Step 1: Fill entire window with silence or background noise --- */
    for (int i = 0; i < SPECTROGRAM_COUNT; i++) {
        for (int j = 0; j < SPECTROGRAM_RES; j++) {
            if (bg_noise_scale > 0.0f) {
                float noise = (learn_rand_float() - 0.5f) * 2.0f * bg_noise_scale * mfcc_fs;
                output[i][j] = clamp_uint8(((noise / mfcc_fs) + 1.0f) * 128.0f);
            } else {
                output[i][j] = 128; /* silence = normalized zero */
            }
        }
    }

    /* --- Step 2: Place keyword at target_start with augmentation --- */
    int dst = target_start;
    for (int src = 0; src < keyword_len && dst < SPECTROGRAM_COUNT; src++) {
        /* Time-compress: skip this frame */
        if (do_time_compress && src == compress_pos)
            continue;

        for (int j = 0; j < SPECTROGRAM_RES; j++) {
            if (j == freq_mask_bin) {
                output[dst][j] = 128; /* masked bin */
                continue;
            }
            float val = captured[src][j] * gain;
            if (bg_noise_scale > 0.0f) {
                /* Add signal on top of existing background noise */
                float existing = ((float)output[dst][j] / 128.0f - 1.0f) * mfcc_fs;
                val = val + existing;
            }
            float normalized = ((val / mfcc_fs) + 1.0f) * 128.0f;
            output[dst][j] = clamp_uint8(normalized);
        }
        dst++;

        /* Time-stretch: duplicate this frame */
        if (do_time_stretch && src == stretch_pos && dst < SPECTROGRAM_COUNT) {
            for (int j = 0; j < SPECTROGRAM_RES; j++) {
                if (j == freq_mask_bin) {
                    output[dst][j] = 128;
                    continue;
                }
                float val = captured[src][j] * gain;
                float normalized = ((val / mfcc_fs) + 1.0f) * 128.0f;
                output[dst][j] = clamp_uint8(normalized);
            }
            dst++;
        }
    }
}

/*---------------------------------------------------------------------------
 * Structured Edge Learning - Shared Buffers & Async Handlers
 *---------------------------------------------------------------------------*/

/* Shared augmented input buffer (accessed by learn_process_handler and
 * akd_learn_fetch_handler across work item invocations) */
__aligned(32) static uint8_t learn_aug_buf[SPECTROGRAM_COUNT][SPECTROGRAM_RES];

/**
 * @brief Learning fetch + chain handler. Runs once per augmentation.
 *        Fetches the Akida learning result, then either chains the next
 *        augmentation or completes the utterance.
 */
static void akd_learn_fetch_handler(struct k_work* work) {
    ARG_UNUSED(work);

    int32_t label = edge_first_class + edge_selected_class;

    /* Retrieve learning result for the completed augmentation */
    if (-EFAILURE == akida_fetch((uint8_t*)learn_aug_buf, akd_op_size, false)) {
        LOG_ERR("learn: fetch EFAILURE for aug %d — retrying", learn_state.current_aug_idx);
        return;
    }

    learn_state.total_fit_calls++;
    int idx = ++learn_state.current_aug_idx;

    if ((idx % 10 == 0) || (idx == learn_state.num_augs)) {
        LOG_INF("learn: fit %d/%d done", idx, learn_state.num_augs);
    }

    if (idx < learn_state.num_augs) {
        /* Generate next augmentation and enqueue it */
        generate_augmented_input(learn_state.captured_mfcc, learn_state.keyword_len, idx,
                                 learn_state.num_augs, learn_aug_buf);

        uint64_t t0 = time_ms();
        int ret;
        do {
            ret = akida_enqueue((uint8_t*)learn_aug_buf, (uint32_t*)dims, &label);
            if ((time_ms() - t0) > ENQUEUE_TIMEOUT_MS) {
                LOG_ERR("learn enqueue timeout at aug %d", idx);
                learn_utterance_complete(); /* graceful abort */
                return;
            }
        } while (ret);

    } else {
        /* All augmentations fetched — advance utterance state machine */
        learn_utterance_complete();
    }
}

/*---------------------------------------------------------------------------
 * Structured Edge Learning - Processing & Completion Handlers
 *---------------------------------------------------------------------------*/

/**
 * @brief Complete the structured learning process: save weights and return
 *        to learn-select mode. The user must explicitly issue `el 0`
 *        (long-press button 0) to leave learn-select and resume inference.
 */
static void complete_structured_learning(void) {
    LOG_INF("learn: COMPLETE - %d utterances, %d total fit() calls", LEARN_NUM_UTTERANCES,
            learn_state.total_fit_calls);

    akida_learn_mode(true);
    if (SUCCESS ==
        save_weights_from_mesh(learn_weights_buff_ptr,
                               saved_learn_weights_ptr->learn_weights_data.learn_weights_size)) {
        saved_learn_weights_ptr->learn_weights_data.label_learnt_val |= 1u << edge_selected_class;
        LOG_INF("learn: weights saved MESH->MEM");

        save_weights_to_flash();
        LOG_INF("learn: weights saved MEM->FLASH");

        learning_completed();
    } else {
        LOG_ERR("learn: akida_save_learn_weights failed for class %u",
                edge_first_class + edge_selected_class);
    }
    akida_learn_mode(false);

    switch_mode(STATE_LEARN_SELECT);
#ifdef CONFIG_AKIDATAG_BOARD
    restore_default_led_state();
#endif
}

/**
 * @brief Advance to next utterance or complete learning.
 *        Called by both sync path (after for-loop) and async path
 *        (from akd_learn_fetch_handler when all augs done).
 */
static void learn_utterance_complete(void) {
    learn_state.current_utterance++;
    if (learn_state.current_utterance >= LEARN_NUM_UTTERANCES) {
        learn_state.sub_state = LEARN_SUB_COMPLETE;
        complete_structured_learning();
    } else {
        learn_state.sub_state = LEARN_SUB_WAITING_FOR_SPEECH;
        learn_state.waiting_since_ts = time_ms();
        learn_state.capture_write_idx = 0;
        learn_state.speech_detected = false;
        LOG_INF("learn: say keyword %d/%d", learn_state.current_utterance + 1,
                LEARN_NUM_UTTERANCES);
        k_work_reschedule(&learn_speech_end_work, K_MSEC(LEARN_SPEECH_END_GAP_MS));
#ifdef CONFIG_AKIDATAG_BOARD
        led_set_state(LED_STATE_LEARN_SPEAK_NOW);
#endif
    }
}

/**
 * @brief Trim captured MFCC buffer to just the keyword region using
 *        per-frame energy analysis.  Shifts keyword frames to the start
 *        of the buffer and returns the trimmed length.
 *
 * @param captured    Float MFCC capture buffer
 * @param total_frames Number of frames currently in the buffer
 * @return Trimmed keyword length (0 if no speech detected)
 */
static int trim_captured_keyword(float captured[][SPECTROGRAM_RES], int total_frames) {
    float max_energy = 0.0f;
    int max_idx = 0;
    float energies[LEARN_CAPTURE_MAX_FRAMES];

    for (int i = 0; i < total_frames; i++) {
        float energy = 0.0f;
        for (int j = 0; j < SPECTROGRAM_RES; j++) {
            float v = captured[i][j];
            energy += (v < 0.0f) ? -v : v;
        }
        energies[i] = energy;
        if (energy > max_energy) {
            max_energy = energy;
            max_idx = i;
        }
    }

    if (max_energy < 1.0f)
        return 0; /* no speech detected */

    float threshold = max_energy * 0.2f;

    /* Find start: scan backward from peak */
    int start = max_idx;
    while (start > 0 && energies[start - 1] > threshold)
        start--;

    /* Find end: scan forward from peak */
    int end = max_idx;
    while (end < total_frames - 1 && energies[end + 1] > threshold)
        end++;

    /* Add 2 frames padding on each side */
    start = (start > 2) ? start - 2 : 0;
    end = (end < total_frames - 3) ? end + 2 : total_frames - 1;

    int trimmed_len = end - start + 1;

    /* Shift keyword to beginning of buffer */
    if (start > 0) {
        memmove(captured[0], captured[start], trimmed_len * SPECTROGRAM_RES * sizeof(float));
    }

    return trimmed_len;
}

/**
 * @brief Work handler: generate augmented inputs and call fit() for one
 *        utterance.  Runs off the audio thread so fit() calls don't block
 *        audio capture.
 */
static void learn_process_handler(struct k_work* work) {
    ARG_UNUSED(work);

    int raw_len = learn_state.capture_write_idx;
    int32_t label = edge_first_class + edge_selected_class;

    int keyword_len = trim_captured_keyword(learn_state.captured_mfcc, raw_len);
    LOG_INF("learn: trimmed to %d frames (was %d)", keyword_len, raw_len);

    if (keyword_len < LEARN_MIN_KEYWORD_FRAMES) {
        LOG_WRN("learn: utterance too short (%d frames), try again", keyword_len);
        learn_state.sub_state = LEARN_SUB_WAITING_FOR_SPEECH;
        learn_state.waiting_since_ts = time_ms();
        learn_state.capture_write_idx = 0;
        learn_state.speech_detected = false;
        LOG_INF("learn: say keyword %d/%d", learn_state.current_utterance + 1,
                LEARN_NUM_UTTERANCES);
        k_work_reschedule(&learn_speech_end_work, K_MSEC(LEARN_SPEECH_END_GAP_MS));
#ifdef CONFIG_AKIDATAG_BOARD
        led_set_state(LED_STATE_LEARN_SPEAK_NOW);
#endif
        return;
    }

    /* Cache context for akd_learn_fetch_handler to use across callbacks */
    learn_state.keyword_len = keyword_len;
    learn_state.num_augs = learn_state.augmentations_per_utterance;
    learn_state.current_aug_idx = 0;

    LOG_INF("learn: processing %d augmented inputs for utterance %d/%d", learn_state.num_augs,
            learn_state.current_utterance + 1, LEARN_NUM_UTTERANCES);
    /* Stays awake for the rest of the session, and is handed back by
     * kws_set_edge_state() on the transition out of STATE_LEARNING. This work
     * item can outlive the session it was queued for - kws_app_stop() and
     * switch_mode() both reach the transition from other threads - so the take
     * doubles as the liveness check: if it declines, the session is already over
     * and there is no reference keeping the chip awake for the enqueues below. */
    if (!akd_learn_wake_take()) {
        LOG_WRN(
            "learn: session ended before this utterance was processed, "
            "dropping it");
        return;
    }

    if (kws_api_selection == DEFAULT_API_SELECTION_ASYNC) {
        /* Async path: generate aug[0], enqueue, arm first fake ISR */
        generate_augmented_input(learn_state.captured_mfcc, keyword_len, 0, learn_state.num_augs,
                                 learn_aug_buf);
        uint64_t t0 = time_ms();
        int ret;
        do {
            ret = akida_enqueue((uint8_t*)learn_aug_buf, (uint32_t*)dims, &label);
            if ((time_ms() - t0) > ENQUEUE_TIMEOUT_MS) {
                LOG_ERR("learn initial enqueue timeout");
                return;
            }
        } while (ret);

    } else {
        /* Sync path: run all augmentations inline (unchanged) */
        for (int i = 0; i < learn_state.num_augs; i++) {
            generate_augmented_input(learn_state.captured_mfcc, keyword_len, i,
                                     learn_state.num_augs, learn_aug_buf);
            akida_fit((uint8_t*)learn_aug_buf, (uint32_t*)dims, &label);
            learn_state.total_fit_calls++;
            if ((i + 1) % 10 == 0 || i == learn_state.num_augs - 1) {
                LOG_INF("learn: fit %d/%d done", i + 1, learn_state.num_augs);
            }
        }
        learn_utterance_complete();
    }
}

/**
 * @brief Delayable work handler for speech-end detection and silence timeout.
 *
 * Fires LEARN_SPEECH_END_GAP_MS (500ms) after the last MFCC callback.
 * - In CAPTURING state: speech ended -> submit processing work.
 * - In WAITING state: check for 5s silence timeout -> re-prompt user.
 */
static void learn_speech_end_handler(struct k_work* work) {
    ARG_UNUSED(work);

    /* This handler re-arms itself, so a cancel alone cannot stop it if the cancel
     * lands while it is running. Checking the state here is what actually ends
     * the loop, and it also stops a stopped app being handed new work. */
    if (cur_kws_edge_state != STATE_LEARNING) {
        return;
    }

    if (learn_state.sub_state == LEARN_SUB_CAPTURING) {
        /* Speech ended - transition to processing */
        learn_state.sub_state = LEARN_SUB_PROCESSING;
        k_work_submit(&learn_process_work);

    } else if (learn_state.sub_state == LEARN_SUB_WAITING_FOR_SPEECH) {
        uint64_t elapsed = time_ms() - learn_state.waiting_since_ts;
        if (elapsed >= LEARN_SILENCE_TIMEOUT_MS) {
            LOG_WRN("learn: no utterance detected (timeout %dms), try again",
                    LEARN_SILENCE_TIMEOUT_MS);
            /* Reset and re-prompt */
            learn_state.waiting_since_ts = time_ms();
            LOG_INF("learn: say keyword %d/%d", learn_state.current_utterance + 1,
                    LEARN_NUM_UTTERANCES);
        }
        /* Keep polling for timeout */
        k_work_reschedule(&learn_speech_end_work, K_MSEC(LEARN_SPEECH_END_GAP_MS));
    }
}

/**
 * @brief Function to save learned weights from mesh into location pointed by
 * passed argument.
 * @param lbl_wts_ptr  - Weights to be saved.
 * @param size - number of bytes to be saved.
 */
static int32_t save_weights_from_mesh(uint8_t* lbl_wts_ptr, uint32_t size) {
    int32_t ret_val = -EFAILURE;
    /* save the learned weights from last layer and update them after programming
     * the model again */
    saved_learn_weights_ptr->learn_weights_data.learn_weights_size =
        akida_save_learn_weights((uint32_t*)lbl_wts_ptr, size);

    if (saved_learn_weights_ptr->learn_weights_data.learn_weights_size ==
        (int32_t)akida_learn_mem_size()) {
        ret_val = SUCCESS;
    }
    return ret_val;
}

/**
 * @brief Learning pipeline callback — receives raw spectrogram index directly
 *        from do_inference(), bypassing the uint8 normalization path.
 */
static void learning_on_spectrogram(int spectrogram_index) {
    /* Number of MFCC frames produced between consecutive do_inference() calls.
     * MFCC_PER_BLOCK (3) * g_inference_period (default 3) = 9 frames per cb. */
    const int frames_per_cb = get_audio_frames_cb();

    switch (learn_state.sub_state) {
        case LEARN_SUB_WAITING_FOR_SPEECH:
            /* The audio_process_thread only calls audio_processor() (and therefore
             * do_inference / this callback) when RMS >= threshold, so receiving a
             * callback here means speech has started. */
            learn_state.sub_state = LEARN_SUB_CAPTURING;
            learn_state.speech_detected = true;
            learn_state.capture_write_idx = 0;
            learn_state.last_callback_ts = time_ms();
            LOG_INF("learn: speech detected, capturing utterance %d/%d...",
                    learn_state.current_utterance + 1, LEARN_NUM_UTTERANCES);
#ifdef CONFIG_AKIDATAG_BOARD
            restore_default_led_state();
#endif
            /* Fall through to capture the first batch of frames */
            /* fallthrough */

        case LEARN_SUB_CAPTURING: {
            /* Copy the latest frames from the circular spectrogram into our linear
             * capture buffer.  spectrogram_index points to where the NEXT frame
             * will be written, so the most recent `frames_per_cb` frames are at
             * indices (spectrogram_index - frames_per_cb) .. (spectrogram_index - 1).
             */
            for (int i = frames_per_cb; i > 0; i--) {
                int src = (spectrogram_index - i + SPECTROGRAM_COUNT) % SPECTROGRAM_COUNT;
                if (learn_state.capture_write_idx < LEARN_CAPTURE_MAX_FRAMES) {
                    for (int j = 0; j < SPECTROGRAM_RES; j++) {
                        learn_state.captured_mfcc[learn_state.capture_write_idx][j] =
                            spectrogram[src][j];
                    }
                    learn_state.capture_write_idx++;
                }
            }
            learn_state.last_callback_ts = time_ms();

            /* Reschedule speech-end timer: if no callback for 500ms, speech ended */
            k_work_reschedule(&learn_speech_end_work, K_MSEC(LEARN_SPEECH_END_GAP_MS));
            break;
        }

        case LEARN_SUB_PROCESSING:
        case LEARN_SUB_COMPLETE:
            /* Do nothing - processing happens in work handler */
            break;
    }

    last_learn_ts = time_ms();
}

static void learning_on_user_input(int input_type) {
    uint32_t cur_ts;
    uint32_t mesh_mem;
    uint64_t duration_us;
    /* Both exit paths below call switch_mode() first, which hands the learning
     * session's wake reference back, and then read the learned weights out of the
     * Akida mesh. Hold a reference of our own across the whole handler so that
     * read cannot land on a clock-gated chip and come back as zeros. */
    AkdWakeScope akd_wake;
    switch (input_type) {
        case USER_INPUT_LP(0):
            leave_edge_learning();
            akida_learn_mode(true);

            /* save the weights to flash only when labels are learnt and edge learning
             * ends */
            if (SUCCESS == save_weights_from_mesh(
                               learn_weights_buff_ptr,
                               saved_learn_weights_ptr->learn_weights_data.learn_weights_size)) {
                if (learn_state.total_fit_calls > 0) {
                    saved_learn_weights_ptr->learn_weights_data.label_learnt_val |=
                        1u << edge_selected_class;
                }
                save_weights_to_flash();
                LOG_INF("Save Weights from MEM->FLASH");
            } else {
                LOG_ERR("Sync:akida_save_learn_weights function has failed for label %u ",
                        edge_first_class + edge_selected_class);
            }

            akida_learn_mode(false);
#ifdef CONFIG_AKIDATAG_BOARD
            restore_default_led_state();
#endif

            break;
        case USER_INPUT_SP(0):
        case USER_INPUT_SP(1):
            cur_ts = k_cycle_get_32();

            switch_mode(STATE_LEARN_SELECT);
            LOG_INF("learning-> learnselect");

            akida_learn_mode(true);

            if (SUCCESS == save_weights_from_mesh(
                               learn_weights_buff_ptr,
                               saved_learn_weights_ptr->learn_weights_data.learn_weights_size)) {
                if (learn_state.total_fit_calls > 0) {
                    saved_learn_weights_ptr->learn_weights_data.label_learnt_val |=
                        1u << edge_selected_class;
                }
                LOG_INF("Save Weights from MESH->MEM");
            } else {
                LOG_ERR("Sync:akida_save_learn_weights function has failed for label %u ",
                        edge_first_class + edge_selected_class);
            }

            akida_learn_mode(false);
            mesh_mem = (k_cycle_get_32() - cur_ts);
            duration_us = k_cyc_to_us_floor64(mesh_mem);
            LOG_INF("mesh_mem = %" PRIu64 " us", duration_us);
#ifdef CONFIG_AKIDATAG_BOARD
            restore_default_led_state();
#endif

            break;
        default:
            break;
    }
}

/* function to run the inference */
extern "C" int infer(int app_index_l) {
    if (app_index_l > 0) {
        LOG_ERR("Illegal model index %d", app_index_l);
        return -1;
    }
    AkdWakeScope akd_wake; /* awake for programming + inference, every exit path */
    end_edge_learning_for_install();

    /* [bench] app end-to-end starts here (whole infer() call). */
    uint64_t bench_t0 = time_ms();
    uint32_t validate_ms = 0, program_ms = 0, prog_cfg_cycles = 0;

    /* Step 1: read header only to get flash_address without touching
     * model_transfer_buffer */
    model_meta_t infer_meta;
    int hdr_ret = file_transfer_read_meta_hdr_only(app_index_l, &infer_meta);
    if (hdr_ret != 0) {
        LOG_ERR("Metadata header unavailable (err %d)", hdr_ret);
        return -1;
    }
    uint32_t use_flash_addr = infer_meta.flash_address;

    /* Step 3: validate model name from the header (model_meta_t.model_name) */
    if (file_transfer_check_model_name(app_index_l, infer_meta.model_name) != 0) {
        LOG_ERR("Model name mismatch for slot %d: '%s'", app_index_l, infer_meta.model_name);
        return -1;
    }

    /* Step 2&4: load data meta and validate flash contents */
    model_data_meta_t infer_data_meta;
    int dm_ret = file_transfer_load_data_meta(app_index_l, &infer_data_meta);
    if (dm_ret == 0) {
        /* Step 4: full SPI flash CRC validation (part of "model loading"). Routing
         * is owned per chunk by the FlashClaim inside spi_flash_read_helper_func(),
         * not by this caller. */
        uint64_t t_val0 = time_ms();
        int val_ret = file_transfer_validate_flash_data(use_flash_addr, &infer_data_meta);
        validate_ms = (uint32_t)(time_ms() - t_val0);
        if (val_ret != 0) {
            LOG_ERR("Flash data validation FAILED for slot %d", app_index_l);
            return -1;
        }
    } else {
        /* Legacy fallback: 4-byte check only */
        LOG_ERR("No data meta file (err %d) ", dm_ret);
        return -1;
    }

    /* Step 5: reload full meta + program_info into model_transfer_buffer.
     * file_transfer_validate_flash_data() may have overwritten it. */
    int meta_ret = file_transfer_load_meta(app_index_l, &infer_meta);
    if (meta_ret != 0) {
        LOG_ERR("Metadata reload failed (err %d)", meta_ret);
        return -1;
    }
    if (update_model_params(infer_meta) != SUCCESS) {
        return -1;
    }

    /* Step 6: program Akida (model loading). Time it with the CONFIG-DMA counter
     * + wall clock (the wall time is what shrinks as the host SPI clock rises). */
    akida_toggle_clock_counter(true);
    uint64_t t_prog0 = time_ms();
    akida_program_flash(model_transfer_buffer, (int)infer_meta.info_data_len,
                        infer_meta.flash_address, &is_el_model);
    program_ms = (uint32_t)(time_ms() - t_prog0);
    /* Absolute config-DMA counter (it latches the model's config-DMA cycle count
     * ~2.1M; a before/after delta reads as noise because it does not advance on a
     * same-model re-program). This count is Akida-internal, host-clock-independent. */
    prog_cfg_cycles = akida_get_config_clock_counter();

    akida_batch_size(1, true);
    app_index = app_index_l;

    if (check_model_compatibility(is_el_model, infer_meta) != SUCCESS) {
        return -1;
    }

    /* clock counter already enabled before programming above */

    uint32_t s_dma_cycls = 0;
    uint64_t s_tick = 0;
    uint64_t e_tick = 0;
    uint32_t inf_time = 0;
    uint32_t e_dma_cycls = 0;
    uint32_t delta_cycle = 0;
    int num_classes = 10;
    int num_neurons_per_class = 1;

    num_classes = g_num_classes;
    num_neurons_per_class = g_num_neurons_per_class;

    int class_id = -1;
    uint32_t inp_shap[] = {infer_meta.input_shape[0], infer_meta.input_shape[1],
                           infer_meta.input_shape[2]};
#ifdef CONFIG_AKIDATAG_BOARD
    if (kws_api_selection == DEFAULT_API_SELECTION_ASYNC) {
        akd_irq_disable();
    }
#endif
    s_dma_cycls = akida_get_clock_counter();
    uint32_t fwd_cyc0 = k_cycle_get_32();
    s_tick = time_ms();
    int ret =
        akida_forward((uint8_t*)inputs[app_index_l], inp_shap, (uint8_t*)akida_output, akd_op_size);
    e_tick = time_ms();
    uint32_t fwd_wall_us = (uint32_t)k_cyc_to_us_floor64(k_cycle_get_32() - fwd_cyc0);
    e_dma_cycls = akida_get_clock_counter();
    delta_cycle = e_dma_cycls - s_dma_cycls;
    inf_time = e_tick - s_tick;
    if (ret == SUCCESS) {
        class_id = get_inferred_class(akida_output, num_classes, num_neurons_per_class);
    } else {
        LOG_ERR(" inference failed ");
        return -1;
    }
    if (app_index_l == 0) {  // kws
        LOG_PRINTK("Class : %d\n", class_id);
        LOG_PRINTK("Word : %s\n",
                   (class_id >= 0 && class_id < kws_new_tags_count) ? kws_new_tags[class_id] : "?");
        kws_model_present = true;
        initiate_kws_inference(is_el_model,
                               {infer_meta.model_info_hdr_crc32, infer_data_meta.data_crc32});
    }

    /* [bench] consolidated per-frequency breakdown for the SPI-clock sweep. */
    uint32_t app_ms = (uint32_t)(time_ms() - bench_t0);
    const char* word =
        (class_id >= 0 && class_id < kws_new_tags_count) ? kws_new_tags[class_id] : "?";
    LOG_PRINTK("[bench] SPI=%u Hz (FREQ.reg=0x%08X)\n", akd_spi_get_frequency(),
               akd_spi_read_freq_reg());
    LOG_PRINTK(
        "[bench]  model-load : crc-validate=%u ms  program=%u ms  "
        "(config-dma=%u cyc ~%u us @%d MHz)\n",
        validate_ms, program_ms, prog_cfg_cycles, prog_cfg_cycles / AKIDA_FREQUENCY_MHZ,
        AKIDA_FREQUENCY_MHZ);
    LOG_PRINTK("[bench]  inference  : dma=%u cyc (%u us @%d MHz)  cpu-wall=%u us\n", delta_cycle,
               delta_cycle / AKIDA_FREQUENCY_MHZ, AKIDA_FREQUENCY_MHZ, fwd_wall_us);
    LOG_PRINTK("[bench]  app-e2e    : %u ms   result: class=%d word=%s\n", app_ms, class_id, word);

    LOG_PRINTK("APP Inference Completed\n");
#ifdef CONFIG_AKIDATAG_BOARD
    if (kws_api_selection == DEFAULT_API_SELECTION_ASYNC) {
        akd_irq_enable();
    }
#endif
    return 0;
}

/* shell cli function to invoke infer function */
static int cmd_infer(const struct shell* shell, size_t argc, char** argv) {
    if (argc != 2) {
        LOG_INF("Usage: infer <string>");
        return -EINVAL;
    }

    char* string = argv[1];
    if (!strcmp(string, "kws")) {
        app_index = 0;
        LOG_INF("inference kws requested, app index %d", app_index);
    } else {
        LOG_ERR("Illegal model inference request");
        return -EINVAL;
    }

    /* Pause the background continuous-KWS threads so this one-shot infer does not
     * race the async thread on the single shared Akida device / SPI bus. */
    bool was_running = kws_app_running;
    if (was_running) {
        kws_app_stop();
    }
    int rc = infer(app_index);
    if (was_running) {
        kws_app_start();
    }
    return rc;
}

#ifdef CONFIG_AKIDATAG_BOARD
/* `app stop` deep idle: PLL off (25 MHz ref) + sleep. */
static void kws_enter_low_power(void) {
    akd_wake_get();
    akd_clk_use_ref(true);
    akd_wake_put();
}
/* `app start` operating state: PLL on (800 MHz, 400 MHz core), host clock
 * restored, asleep until the first inference. */
static void kws_exit_low_power(void) {
    akd_wake_get();
    akd_clk_use_ref(false);
    akd_spi_set_clock(CONFIG_AKD_SPI_FREQ_HZ);
    akd_wake_put();
}
#endif

static int cmd_app(const struct shell* shell, size_t argc, char** argv) {
    LOG_INF("cmd exec argc %d", argc);
    if (argc > 1) {
        if (argc > 2 && !strcmp(argv[1], "verbose")) {
            verbose_on = atoi(argv[2]);
            LOG_INF("verbose_on = %d", verbose_on);
        } else if (!strcmp(argv[1], "stop")) {
            kws_app_stop();
#ifdef CONFIG_AKIDATAG_BOARD
            kws_enter_low_power();
#endif
        } else if (!strcmp(argv[1], "start")) {
#ifdef CONFIG_AKIDATAG_BOARD
            kws_exit_low_power();
#endif
            kws_app_start();
        } else if (!strcmp(argv[1], "el")) {
            if (argc > 2) {
                edge_learning_cmd_process(atoi(argv[2]));
            }
        } else if (argc > 2 && !strcmp(argv[1], "rms")) {
            kws_cfg_err_t e = kws_config_set_from_string(KWS_PARAM_RMS, argv[2]);
            if (e == KWS_CFG_OK || e == KWS_CFG_ERR_NVS)
                LOG_INF("rms_threshold = %d", rms_threshold);
            else
                LOG_ERR("rms set failed (err %d)", (int)e);
        } else if (argc > 2 && !strcmp(argv[1], "debounce")) {
            kws_cfg_err_t e = kws_config_set_from_string(KWS_PARAM_DEBOUNCE_MS, argv[2]);
            if (e == KWS_CFG_OK || e == KWS_CFG_ERR_NVS)
                LOG_INF("kws_debounce_time = %u ms", kws_debounce_time);
            else
                LOG_ERR("debounce set failed (err %d)", (int)e);
        } else if (argc > 2 && !strcmp(argv[1], "alpha")) {
            smoothing_alpha = atof(argv[2]);
            if (smoothing_alpha < 0.0f)
                smoothing_alpha = 0.0f;
            if (smoothing_alpha > 1.0f)
                smoothing_alpha = 1.0f;
            LOG_INF("smoothing_alpha = %.2f", smoothing_alpha);
        } else if (argc > 2 && !strcmp(argv[1], "chiming")) {
            kws_cfg_err_t e = kws_config_set_from_string(KWS_PARAM_CHIMING, argv[2]);
            if (e == KWS_CFG_OK || e == KWS_CFG_ERR_NVS)
                LOG_INF("chiming_threshold = %d", chiming_threshold);
            else
                LOG_ERR("chiming set failed (err %d)", (int)e);
        } else if (argc > 2 && !strcmp(argv[1], "score")) {
            score_threshold = atof(argv[2]);
            if (score_threshold < 0.0f)
                score_threshold = 0.0f;
            if (score_threshold > 1.0f)
                score_threshold = 1.0f;
            LOG_INF("score_threshold = %.2f", score_threshold);
        } else if (argc > 2 && !strcmp(argv[1], "speech")) {
            kws_cfg_err_t e = kws_config_set_from_string(KWS_PARAM_SPEECH_TIMEOUT, argv[2]);
            if (e == KWS_CFG_OK || e == KWS_CFG_ERR_NVS)
                LOG_INF("speech_active_time_ms = %d ms", speech_active_time_ms);
            else
                LOG_ERR("speech set failed (err %d)", (int)e);
        } else if (!strcmp(argv[1], "reset")) {
            kws_cfg_err_t e = kws_config_reset_to_defaults();
            LOG_INF("app reset: defaults restored%s",
                    e == KWS_CFG_ERR_NVS ? " (NVS save warned)" : "");
            LOG_INF("  rms_threshold    = %d", rms_threshold);
            LOG_INF("  debounce_time    = %u ms", kws_debounce_time);
            LOG_INF("  smoothing_alpha  = %.2f", smoothing_alpha);
            LOG_INF("  score_threshold  = %.2f", score_threshold);
            LOG_INF("  chiming_threshold= %d", chiming_threshold);
            LOG_INF("  speech_timeout   = %d ms", speech_active_time_ms);
        } else if (argc > 2 && !strcmp(argv[1], "metrics")) {
            metrics_on = atoi(argv[2]);
            LOG_INF("metrics_on = %d", metrics_on);
        } else if (argc > 2 && !strcmp(argv[1], "micgain")) {
            /* Change the PDM microphone gain. Stop the pipeline, reconfigure the
             * DMIC, then restart if it was running. */
            uint8_t gain = (uint8_t)strtoul(argv[2], NULL, 0);
            bool was_running = kws_app_running;
            if (was_running) {
                kws_app_stop();
            }
            int rc = audio_set_mic_gain(gain);
            if (rc != 0) {
                LOG_ERR("micgain failed (err %d); still 0x%02x", rc, audio_get_mic_gain());
            }
            if (was_running) {
                kws_app_start();
            }
        } else if (argc > 2 && !strcmp(argv[1], "blkms")) {
            /* Change the PDM capture block size (ms). Stop the pipeline, reconfigure
             * the DMA, then restart if it was running. Must be a multiple of 20 ms. */
            uint32_t ms = strtoul(argv[2], NULL, 0);
            bool was_running = kws_app_running;
            if (was_running) {
                kws_app_stop();
            }
            int rc = audio_set_block_ms(ms);
            if (rc != 0) {
                LOG_ERR("blkms failed (err %d); still %u ms", rc, audio_get_block_ms());
            } else {
                LOG_INF("audio block size = %u ms", audio_get_block_ms());
            }
            if (was_running) {
                kws_app_start();
            }
        } else if (!strcmp(argv[1], "show")) {
            LOG_INF("=== App Parameters (app <cmd> <val>) ===");
            LOG_INF("  verbose          = %d          [app verbose <0|1|2|3>]", verbose_on);
            LOG_INF("  rms_threshold    = %d          [app rms <val>]", rms_threshold);
            LOG_INF("  debounce_time    = %u ms       [app debounce <ms>]", kws_debounce_time);
            LOG_INF("  smoothing_alpha  = %.2f        [app alpha <0.0-1.0>]", smoothing_alpha);
            LOG_INF("  score_threshold  = %.2f        [app score <0.0-1.0>]", score_threshold);
            LOG_INF("  chiming_threshold= %d          [app chiming <n>]", chiming_threshold);
            LOG_INF("  speech_timeout   = %d ms       [app speech <ms>]", speech_active_time_ms);
            LOG_INF("  metrics          = %d          [app metrics <0|1>]", metrics_on);
            LOG_INF("  block_size       = %u ms       [app blkms <20|40|60|80>]",
                    audio_get_block_ms());
            LOG_INF("  mic_gain         = 0x%02x (%+.1f dB) [app micgain <0x00-0x50>]",
                    audio_get_mic_gain(),
                    (double)(audio_get_mic_gain() - AUDIO_MIC_GAIN_DEFAULT) * 0.5);
            LOG_INF("=========================================");
        } else {
            LOG_INF("App Commands:");
            LOG_INF("  app verbose <0|1|2|3> (0=off, 1=pipeline, 2=+idle rms, 3=+every block)");
            LOG_INF("  app rms <val>");
            LOG_INF("  app debounce <ms>");
            LOG_INF("  app alpha <0.0-1.0>");
            LOG_INF("  app score <0.0-1.0>");
            LOG_INF("  app chiming <n>");
            LOG_INF("  app speech <ms>");
            LOG_INF("  app reset                (restore all KWS params to defaults)");
            LOG_INF("  app metrics <0|1>");
            LOG_INF("  app blkms <ms>           (PDM block size, multiple of 20)");
            LOG_INF("  app micgain <val>        (PDM gain, 0x28 = 0 dB, 0.5 dB steps)");
            LOG_INF("  app show");
            LOG_INF("  app start                (resume KWS pipeline)");
            LOG_INF("  app stop                 (halt KWS pipeline)");
            LOG_INF("  app el <n>");
        }
    }

    return 0;
}
void edge_learning_cmd_process(uint8_t value) {
    LOG_INF("cur_kws_edge_state %d", cur_kws_edge_state);
    if (value == USER_INPUT_LP(0) && in_edge_learning()) {
        end_edge_learning();
    } else if (is_el_model) {
        kws_edge_state[cur_kws_edge_state].on_user_input(value);
    } else {
        LOG_ERR(" illegal request, this is not an edge learning model");
        return;
    }
    kws_state_report();
}

/**
 * @brief Shell command to set KWS (Keyword Spotting) API mode
 *
 * This command allows switching between Sync and Async modes at runtime.
 *
 * Usage:
 *   kws_mode <sync|async>
 *
 * @param shell Shell instance used for printing output
 * @param argc  Argument count
 * @param argv  Argument vector (expects mode as argv[1])
 *
 * @return 0 on success, negative error code on failure
 */
static int cmd_kws_mode(const struct shell* shell, size_t argc, char** argv) {
    if (argc < 2) {
        shell_print(shell, "Usage: kws_mode <sync|async>");
        return -EINVAL;
    }

    if (strcmp(argv[1], "async") == 0) {
#ifdef CONFIG_AKIDATAG_BOARD
        akida_init(DEFAULT_API_SELECTION_ASYNC);
        shell_print(shell, "Switched to ASYNC mode");
#else
        shell_print(shell,
                    "Warning: Async mode is not supported on nRF DK board. "
                    "Falling back to Sync mode.\n");
        return -EINVAL;
#endif

    } else if (strcmp(argv[1], "sync") == 0) {
        akida_init(DEFAULT_API_SELECTION_SYNC);
        shell_print(shell, "Switched to SYNC mode");

    } else {
        shell_print(shell, "Invalid mode. Use sync or async");
        return -EINVAL;
    }

    return 0;
}

/**
 * @brief Shell command to retrieve the current KWS API mode
 *
 * This command prints the currently active Keyword Spotting (KWS) mode
 * based on the global `kws_api_selection` setting.
 *
 * Behavior:
 * - Displays "ASYNC" if async mode is enabled.
 * - Displays "SYNC" if sync mode is enabled.
 *
 * Usage:
 *   kws_mode_get
 *
 * @param shell Shell instance used for output
 * @param argc  Argument count (unused)
 * @param argv  Argument vector (unused)
 *
 * @return Always returns 0
 */
static int cmd_kws_mode_get(const struct shell* shell, size_t argc, char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);

    if (kws_api_selection == DEFAULT_API_SELECTION_ASYNC) {
        shell_print(shell, "Current mode: ASYNC");
    } else {
        shell_print(shell, "Current mode: SYNC");
    }

    return 0;
}

/* Command to set mode */
SHELL_CMD_REGISTER(kws_mode, NULL, "Set KWS mode: kws_mode <sync|async>", cmd_kws_mode);

/* Command to get current mode */
SHELL_CMD_REGISTER(kws_mode_get, NULL, "Get current KWS mode", cmd_kws_mode_get);

SHELL_CMD_REGISTER(app, NULL, "App Commands", cmd_app);

SHELL_CMD_REGISTER(infer, NULL, "Start the Inference: infer", cmd_infer);
