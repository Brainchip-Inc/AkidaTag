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

#endif
