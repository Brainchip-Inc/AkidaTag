#ifndef BLE_FRAME_H
#define BLE_FRAME_H

/**
 * @brief Send a pre-formatted NUS frame to the connected phone
 *
 * Waits up to 500 ms for the Bluetooth stack to free a notification buffer, so
 * a multi-frame reply is delayed rather than cut short.
 *
 * @param frame Null-terminated string to transmit
 * @return 0 on success, -ENOTCONN if no phone is subscribed, -ENOMEM if no
 *         buffer was freed in time, or a negative errno propagated from
 *         bt_nus_send
 */
int send_frame(const char* frame);

/**
 * @brief Send one data part as a complete single frame
 *
 * @param data_part Null-terminated "<cmd>:<data>\r", at most 96 characters
 * @return What send_frame() returns
 */
int send_single_frame(const char* data_part);

/**
 * @brief Send one data part as one frame of a reply
 *
 * @param frame_type  0 single, 1 first, 2 middle or 3 last frame
 * @param frame_index The frame's index within its reply
 * @param data_part   Null-terminated "<cmd>:<data>\r", at most 96 characters
 * @return What send_frame() returns
 */
int send_data_part_frame(int frame_type, int frame_index, const char* data_part);

#endif
