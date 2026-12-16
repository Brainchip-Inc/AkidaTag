#include <errno.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "akida.h"

extern "C" {
#include "error.h"
#include "gpio/gpio.h"
#include "model_slot.h"
}

LOG_MODULE_REGISTER(model_slot, LOG_LEVEL_INF);

static int loaded_slot = -1;

static K_MUTEX_DEFINE(model_lock);

#define INFERENCE_QUEUE_STACK_SIZE 4096
#define INFERENCE_QUEUE_PRIORITY 7

K_THREAD_STACK_DEFINE(inference_queue_stack, INFERENCE_QUEUE_STACK_SIZE);
static struct k_work_q inference_queue;

static int start_inference_queue(void) {
    const struct k_work_queue_config config = {.name = "inference"};

    k_work_queue_start(&inference_queue, inference_queue_stack,
                       K_THREAD_STACK_SIZEOF(inference_queue_stack), INFERENCE_QUEUE_PRIORITY,
                       &config);
    return 0;
}
SYS_INIT(start_inference_queue, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

extern "C" void model_slot_submit(struct k_work* work) {
    k_work_submit_to_queue(&inference_queue, work);
}

/**
 * @brief Check a slot's stored records and leave its program info in
 *        model_transfer_buffer.
 *
 * @param slot       Model slot to check.
 * @param meta       Receives the stored header.
 * @param data_meta  Receives the stored program data record.
 * @return 0, -ENOENT when the slot holds no model, or -EIO when a check fails.
 */
static int load_slot(int slot, model_meta_t* meta, model_data_meta_t* data_meta) {
    int rc = file_transfer_read_meta_hdr_only(slot, meta);
    if (rc != 0) {
        return rc == 1 ? -ENOENT : -EIO;
    }
    if (file_transfer_check_model_name(slot, meta->model_name) != 0) {
        return -EIO;
    }
    rc = file_transfer_load_data_meta(slot, data_meta);
    if (rc != 0) {
        return rc == 1 ? -ENOENT : -EIO;
    }
    if (file_transfer_validate_flash_data(meta->flash_address, data_meta) != 0) {
        return -EIO;
    }
    /* Read last: the flash validation above overwrites model_transfer_buffer. */
    if (file_transfer_load_meta(slot, meta) != 0) {
        return -EIO;
    }
    return 0;
}

/**
 * @brief Replace the AKD1500's model with the program info in
 *        model_transfer_buffer.
 *
 * @param meta       Header of the model to program.
 * @param can_learn  Receives 1 when the program has a learning layer, else 0.
 * @return 0, or -EIO when the AKD1500 refuses the program.
 */
static int program_loaded_info(const model_meta_t* meta, uint8_t* can_learn) {
    loaded_slot = -1;
    akida_toggle_clock_counter(true);
    if (akida_program_flash(model_transfer_buffer, (int)meta->info_data_len, meta->flash_address,
                            can_learn) != SUCCESS) {
        return -EIO;
    }
    akida_batch_size(1, true);
    return 0;
}

extern "C" int model_slot_program(int slot, model_meta_t* meta, model_data_meta_t* data_meta,
                                  uint8_t* can_learn) {
    k_mutex_lock(&model_lock, K_FOREVER);
    akd_wake_get();

    int64_t start_ms = k_uptime_get();
    int rc = load_slot(slot, meta, data_meta);
    int64_t validated_ms = k_uptime_get();
    if (rc == 0) {
        rc = program_loaded_info(meta, can_learn);
    }
    if (rc == 0) {
        loaded_slot = slot;
        LOG_INF("slot %d programmed: validate %lld ms, program %lld ms (%u config-dma cycles)",
                slot, validated_ms - start_ms, k_uptime_get() - validated_ms,
                akida_get_config_clock_counter());
    } else if (rc == -ENOENT) {
        LOG_INF("slot %d holds no model", slot);
    } else {
        LOG_ERR("slot %d not programmed (err %d)", slot, rc);
    }

    akd_wake_put();
    k_mutex_unlock(&model_lock);
    return rc;
}

extern "C" int model_slot_program_fixed_shape(int slot, uint32_t rows, uint32_t columns,
                                              uint32_t outputs, model_meta_t* meta,
                                              model_data_meta_t* data_meta) {
    uint8_t can_learn = 0;

    int rc = model_slot_program(slot, meta, data_meta, &can_learn);
    if (rc != 0) {
        return rc;
    }
    const uint32_t stored_outputs =
        meta->output_shape[0] * meta->output_shape[1] * meta->output_shape[2];
    if (meta->input_shape[0] != rows || meta->input_shape[1] != columns ||
        meta->input_shape[2] != 1 || stored_outputs != outputs || can_learn) {
        LOG_ERR("slot %d model takes %ux%ux%u with %u outputs; its use case needs %ux%ux1 with %u",
                slot, meta->input_shape[0], meta->input_shape[1], meta->input_shape[2],
                stored_outputs, rows, columns, outputs);
        return -EIO;
    }
    return 0;
}

extern "C" int model_slot_loaded(void) {
    return loaded_slot;
}

extern "C" void model_slot_lock(void) {
    k_mutex_lock(&model_lock, K_FOREVER);
}

extern "C" void model_slot_unlock(void) {
    k_mutex_unlock(&model_lock);
}
