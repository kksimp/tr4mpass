#ifndef DFU_ENTER_H
#define DFU_ENTER_H

#include "device/device.h"

/*
 * dfu_enter_from_normal -- Put a normal-mode device into recovery,
 * then guide the user into DFU.  Blocks until the device appears in
 * DFU mode or timeout.  Returns 0 on success, -1 on failure.
 */
int dfu_enter_from_normal(device_info_t *dev);

/*
 * dfu_enter_from_recovery -- Guide the user from recovery mode into
 * DFU mode.  Polls for DFU appearance.  Returns 0 on success, -1 on
 * failure/timeout.
 */
int dfu_enter_from_recovery(void);

/*
 * dfu_find_recovery_device -- Check if an Apple device is in recovery
 * mode (VID 0x05AC, PID 0x1281).  Returns 1 if found, 0 if not.
 */
int dfu_find_recovery_device(void);

#endif /* DFU_ENTER_H */
