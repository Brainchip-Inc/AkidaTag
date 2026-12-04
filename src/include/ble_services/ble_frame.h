#ifndef BLE_FRAME_H
#define BLE_FRAME_H

/**
 * @brief Send a pre-formatted NUS frame to the connected phone
 *
 * Waits only while the Bluetooth stack has no free buffer for it.
 *
 * @param frame Null-terminated string to transmit
 * @return 0 on success, -ENOTCONN if no active connection, or a negative errno
 *         propagated from bt_nus_send
 */
int send_frame(const char* frame);

#endif
