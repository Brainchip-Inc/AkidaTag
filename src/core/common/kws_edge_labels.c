/* Custom labels for the edge learning classes, stored next to the learned
 * weights as one fixed-size, NUL-padded record per class. */

#include "kws_edge_labels.h"

#include <errno.h>
#include <string.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/printk.h>

LOG_MODULE_REGISTER(kws_edge_labels, CONFIG_LOG_DEFAULT_LEVEL);

#define LABELS_FILE_NAME "/ext/kwslbl.bin"

static K_MUTEX_DEFINE(labels_lock);
/** Custom label per class; an empty one means the default */
static char custom_labels[KWS_EDGE_MAX_CLASSES][KWS_EDGE_LABEL_SIZE];
static uint32_t first_class_id;
static uint32_t class_count;

/** True when c may appear in a label. */
static bool is_label_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' ||
           c == '-' || c == '_';
}

/** Check a label against the length limit and the character set. */
static kws_label_err_t check_label(const char* text, size_t len) {
    if (len > KWS_EDGE_LABEL_MAX_LEN) {
        return KWS_LABEL_ERR_LEN;
    }
    if (len > 0 && (text[0] == ' ' || text[len - 1] == ' ')) {
        return KWS_LABEL_ERR_CHARS;
    }
    for (size_t i = 0; i < len; i++) {
        if (!is_label_char(text[i])) {
            return KWS_LABEL_ERR_CHARS;
        }
    }
    return KWS_LABEL_OK;
}

/** Load the stored labels, if they exist and fit the current classes. Returns
 *  true when they were applied. Called with labels_lock held. */
static bool load_labels(void) {
    struct fs_dirent entry;
    const size_t size = class_count * KWS_EDGE_LABEL_SIZE;
    if (fs_stat(LABELS_FILE_NAME, &entry) != 0 || entry.size != size) {
        return false;
    }

    struct fs_file_t file;
    fs_file_t_init(&file);
    if (fs_open(&file, LABELS_FILE_NAME, FS_O_READ) != 0) {
        return false;
    }
    ssize_t read = fs_read(&file, custom_labels, size);
    fs_close(&file);

    bool valid = (read == (ssize_t)size);
    for (uint32_t i = 0; valid && i < class_count; i++) {
        const char* label = custom_labels[i];
        valid = label[KWS_EDGE_LABEL_MAX_LEN] == '\0' &&
                check_label(label, strlen(label)) == KWS_LABEL_OK;
    }
    if (!valid) {
        memset(custom_labels, 0, sizeof(custom_labels));
        LOG_WRN("stored labels are invalid, using the defaults");
    }
    return valid;
}

/** Write every label of the current classes. Returns 0 or a negative errno.
 *  Called with labels_lock held. */
static int store_labels(void) {
    struct fs_file_t file;
    fs_file_t_init(&file);
    int rc = fs_open(&file, LABELS_FILE_NAME, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
    if (rc != 0) {
        return rc;
    }
    const size_t size = class_count * KWS_EDGE_LABEL_SIZE;
    ssize_t written = fs_write(&file, custom_labels, size);
    rc = fs_close(&file);
    if (written != (ssize_t)size) {
        return written < 0 ? (int)written : -EIO;
    }
    return rc;
}

/** Delete the stored labels, if there are any. Called with labels_lock held. */
static void delete_stored_labels(void) {
    struct fs_dirent entry;
    /* fs_unlink() logs an error for a missing file, the usual case here. */
    if (fs_stat(LABELS_FILE_NAME, &entry) != 0) {
        return;
    }
    int rc = fs_unlink(LABELS_FILE_NAME);
    if (rc != 0) {
        LOG_ERR("could not delete %s (err %d)", LABELS_FILE_NAME, rc);
    }
}

void kws_edge_labels_init(uint32_t first_class, uint32_t count, bool keep_stored) {
    k_mutex_lock(&labels_lock, K_FOREVER);
    first_class_id = first_class;
    class_count = MIN(count, KWS_EDGE_MAX_CLASSES);
    memset(custom_labels, 0, sizeof(custom_labels));
    if (!keep_stored || !load_labels()) {
        delete_stored_labels();
    }
    k_mutex_unlock(&labels_lock);
}

void kws_edge_labels_reset(void) {
    k_mutex_lock(&labels_lock, K_FOREVER);
    memset(custom_labels, 0, sizeof(custom_labels));
    delete_stored_labels();
    k_mutex_unlock(&labels_lock);
}

kws_label_err_t kws_edge_label_set(uint32_t index, const char* text, size_t len) {
    k_mutex_lock(&labels_lock, K_FOREVER);
    kws_label_err_t err = (index < class_count) ? check_label(text, len) : KWS_LABEL_ERR_INDEX;
    if (err == KWS_LABEL_OK) {
        char previous[KWS_EDGE_LABEL_SIZE];
        memcpy(previous, custom_labels[index], sizeof(previous));
        memset(custom_labels[index], 0, KWS_EDGE_LABEL_SIZE);
        memcpy(custom_labels[index], text, len);
        int rc = store_labels();
        if (rc != 0) {
            LOG_ERR("could not store the labels (err %d)", rc);
            memcpy(custom_labels[index], previous, sizeof(previous));
            err = KWS_LABEL_ERR_FS;
        }
    }
    k_mutex_unlock(&labels_lock);
    return err;
}

void kws_edge_label_get(uint32_t index, char label[KWS_EDGE_LABEL_SIZE]) {
    k_mutex_lock(&labels_lock, K_FOREVER);
    if (index < class_count && custom_labels[index][0] != '\0') {
        memcpy(label, custom_labels[index], KWS_EDGE_LABEL_SIZE);
    } else {
        snprintk(label, KWS_EDGE_LABEL_SIZE, "cls_%u", first_class_id + index);
    }
    k_mutex_unlock(&labels_lock);
}
