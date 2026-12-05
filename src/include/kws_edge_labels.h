#ifndef KWS_EDGE_LABELS_H
#define KWS_EDGE_LABELS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "kws_app.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Longest custom label, in characters */
#define KWS_EDGE_LABEL_MAX_LEN 16
/** Size of a buffer that holds any label, custom or default, with its NUL */
#define KWS_EDGE_LABEL_SIZE (KWS_EDGE_LABEL_MAX_LEN + 1)

/** Result of setting a label */
typedef enum {
    KWS_LABEL_OK = 0,
    KWS_LABEL_ERR_STATE, /**< the loaded model cannot learn */
    KWS_LABEL_ERR_INDEX, /**< not an edge learning class index */
    KWS_LABEL_ERR_LEN,   /**< longer than KWS_EDGE_LABEL_MAX_LEN */
    KWS_LABEL_ERR_CHARS, /**< outside [A-Za-z0-9 _-], or a leading or trailing space */
    KWS_LABEL_ERR_FS,    /**< the labels could not be stored */
} kws_label_err_t;

/**
 * @brief Set up the labels for the edge learning classes of the model just
 *        programmed.
 *
 * Every class starts with its default label, cls_<class id>. With keep_stored
 * the custom labels stored for these classes are applied; without it they are
 * deleted, since the learned data they named is gone.
 *
 * @param first_class Class id of the first edge learning class.
 * @param count       Number of edge learning classes, at most
 *                    KWS_EDGE_MAX_CLASSES.
 * @param keep_stored True when the stored learned data was loaded for this
 *                    model.
 */
void kws_edge_labels_init(uint32_t first_class, uint32_t count, bool keep_stored);

/**
 * @brief Return every class to its default label and delete the stored labels.
 */
void kws_edge_labels_reset(void);

/**
 * @brief Set and store the label of one edge learning class.
 *
 * @param index Class index, counted from the first edge learning class.
 * @param text  Label characters, not NUL-terminated. An empty label restores
 *              the default.
 * @param len   Number of characters in text.
 * @return KWS_LABEL_OK, or the reason the label was refused. On
 *         KWS_LABEL_ERR_FS the previous label stays.
 */
kws_label_err_t kws_edge_label_set(uint32_t index, const char* text, size_t len);

/**
 * @brief Get the current label of one edge learning class.
 *
 * @param index Class index, counted from the first edge learning class.
 * @param label Receives the custom label, or the default cls_<class id>.
 */
void kws_edge_label_get(uint32_t index, char label[KWS_EDGE_LABEL_SIZE]);

#ifdef __cplusplus
}
#endif

#endif /* KWS_EDGE_LABELS_H */
