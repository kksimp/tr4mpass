/*
 * dfu_enter.c -- Automated DFU mode entry.
 *
 * Normal mode:    ideviceenterrecovery -> recovery -> guide DFU entry
 * Recovery mode:  guide DFU entry with polling
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <libusb.h>
#include "device/dfu_enter.h"
#include "device/usb_dfu.h"
#include "util/log.h"

#define DFU_POLL_TIMEOUT  60   /* seconds to wait for DFU appearance */
#define RECOVERY_TIMEOUT  30   /* seconds to wait for recovery mode */

int
dfu_find_recovery_device(void)
{
    libusb_context *ctx = usb_dfu_ctx();
    libusb_device **devs = NULL;
    ssize_t count, i;
    int found = 0;

    if (!ctx)
        return 0;

    count = libusb_get_device_list(ctx, &devs);
    if (count < 0)
        return 0;

    for (i = 0; i < count; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(devs[i], &desc) != LIBUSB_SUCCESS)
            continue;
        if (desc.idVendor == APPLE_VID && desc.idProduct == RECOVERY_PID) {
            found = 1;
            break;
        }
    }

    libusb_free_device_list(devs, 1);
    return found;
}

static int
poll_for_dfu(int timeout_sec)
{
    time_t start = time(NULL);
    libusb_device_handle *handle = NULL;
    uint8_t iserial = 0;

    while ((long)(time(NULL) - start) < (long)timeout_sec) {
        if (usb_dfu_find(&handle, &iserial) == 0) {
            usb_dfu_close(handle);
            return 0;
        }
        sleep(1);
    }
    return -1;
}

static int
poll_for_recovery(int timeout_sec)
{
    time_t start = time(NULL);

    while ((long)(time(NULL) - start) < (long)timeout_sec) {
        if (dfu_find_recovery_device())
            return 0;
        sleep(1);
    }
    return -1;
}

static void
print_dfu_instructions(void)
{
    printf("\n");
    printf("=== Enter DFU Mode Now ===\n");
    printf("\n");
    printf("  iPhone 8 / X and newer (no Home button):\n");
    printf("    1. Quick-press Volume Up\n");
    printf("    2. Quick-press Volume Down\n");
    printf("    3. Hold Side button until screen goes black\n");
    printf("    4. Hold Side + Volume Down for 5 seconds\n");
    printf("    5. Release Side, keep holding Volume Down for 10 seconds\n");
    printf("\n");
    printf("  iPhone 7 / 7 Plus:\n");
    printf("    1. Hold Side + Volume Down for 10 seconds\n");
    printf("    2. Release Side, keep holding Volume Down for 5 seconds\n");
    printf("\n");
    printf("  iPhone 6s and older (Home button):\n");
    printf("    1. Hold Power + Home for 10 seconds\n");
    printf("    2. Release Power, keep holding Home for 5 seconds\n");
    printf("\n");
    printf("  Screen must be completely black (no Apple logo).\n");
    printf("  Waiting for DFU device...\n\n");
}

int
dfu_enter_from_recovery(void)
{
    log_info("dfu_enter: device is in recovery mode, guiding to DFU");

    print_dfu_instructions();

    if (poll_for_dfu(DFU_POLL_TIMEOUT) == 0) {
        log_info("dfu_enter: DFU device detected");
        printf("[+] Device entered DFU mode.\n\n");
        return 0;
    }

    log_error("dfu_enter: DFU device not detected within %ds", DFU_POLL_TIMEOUT);
    printf("[-] Timed out waiting for DFU mode. Try again.\n");
    return -1;
}

int
dfu_enter_from_normal(device_info_t *dev)
{
    char cmd[512];

    if (!dev || !dev->udid[0]) {
        log_error("dfu_enter: no UDID available");
        return -1;
    }

    log_info("dfu_enter: sending device %s to recovery mode", dev->udid);
    printf("[*] Sending device to recovery mode...\n");

    snprintf(cmd, sizeof(cmd), "ideviceenterrecovery %s 2>&1", dev->udid);

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        log_error("dfu_enter: failed to run ideviceenterrecovery");
        return -1;
    }

    char buf[256] = {0};
    while (fgets(buf, sizeof(buf), fp))
        log_debug("ideviceenterrecovery: %s", buf);

    int rc = pclose(fp);
    if (!WIFEXITED(rc) || WEXITSTATUS(rc) != 0) {
        log_error("dfu_enter: ideviceenterrecovery failed (exit=%d)",
                  WIFEXITED(rc) ? WEXITSTATUS(rc) : -1);
        return -1;
    }

    /* Release lockdownd/idevice handles since the device is rebooting */
    if (dev->lockdown) {
        lockdownd_client_free(dev->lockdown);
        dev->lockdown = NULL;
    }
    if (dev->handle) {
        idevice_free(dev->handle);
        dev->handle = NULL;
    }

    log_info("dfu_enter: waiting for device to enter recovery mode");
    printf("[*] Waiting for recovery mode...\n");

    if (poll_for_recovery(RECOVERY_TIMEOUT) != 0) {
        log_error("dfu_enter: device did not enter recovery mode");
        return -1;
    }

    log_info("dfu_enter: device in recovery mode, now guide to DFU");
    sleep(2);

    return dfu_enter_from_recovery();
}
