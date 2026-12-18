#ifndef MODEL_SLOT_H
#define MODEL_SLOT_H

#include <stdint.h>

#include "ble_services/file_transfer.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate the model stored in a slot and program the AKD1500 with it.
 *
 * Checks the stored header, its model name, the program data in flash against
 * its CRC and the program info against its CRC, then programs the AKD1500 and
 * sets a batch size of one. A slot that fails a check leaves the AKD1500 as it
 * was. Takes its own AKD1500 wake reference and the model lock, so it waits for
 * an inference that holds the lock.
 *
 * @param slot       Model slot to program.
 * @param meta       Receives the stored header.
 * @param data_meta  Receives the stored program data record.
 * @param can_learn  Receives 1 when the program has a learning layer, else 0.
 * @return 0 on success, -ENOENT when the slot holds no model, -EIO when a check
 *         fails or the AKD1500 refuses the program, in which case it holds no
 *         model afterwards.
 */
int model_slot_program(int slot, model_meta_t* meta, model_data_meta_t* data_meta,
                       uint8_t* can_learn);

/**
 * @brief Program a slot's model as model_slot_program() does, then check it has
 *        the shape its use case feeds it and no learning layer.
 *
 * @param slot       Model slot to program.
 * @param rows       Input rows the use case sends.
 * @param columns    Input columns the use case sends; the input has one channel.
 * @param outputs    Values the use case reads from one inference.
 * @param meta       Receives the stored header.
 * @param data_meta  Receives the stored program data record.
 * @return 0, -ENOENT when the slot holds no model, or -EIO, also when the shape
 *         is another or the model can learn.
 */
int model_slot_program_fixed_shape(int slot, uint32_t rows, uint32_t columns, uint32_t outputs,
                                   model_meta_t* meta, model_data_meta_t* data_meta);

/**
 * @brief Queue work on the inference thread, which every use case beside
 *        keyword spotting shares as only one of them runs at a time.
 *
 * The thread starts at boot. Work runs in the order it was queued, off the
 * thread that sampled its input.
 *
 * @param work  Work item to run; queueing one that is already queued does nothing.
 */
struct k_work;
void model_slot_submit(struct k_work* work);

/**
 * @brief Slot whose model the AKD1500 holds.
 *
 * @return The slot, or -1 when the AKD1500 holds no model.
 */
int model_slot_loaded(void);

/**
 * @brief Take the lock that keeps the AKD1500's model from changing.
 *
 * Hold it across an inference that must run on one slot's model, and check
 * model_slot_loaded() after taking it.
 */
void model_slot_lock(void);

/**
 * @brief Release the lock model_slot_lock() took.
 */
void model_slot_unlock(void);

#ifdef __cplusplus
}
#endif

#endif /* MODEL_SLOT_H */
