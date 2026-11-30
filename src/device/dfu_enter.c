/*
 * dfu_enter.c -- Automated DFU mode entry.
 *
 * Three strategies, tried in order:
 *   1. USB bus reset from recovery (libirecovery) — sometimes triggers
 *      DFU on checkm8-vulnerable SoCs (A5-A11).
 *   2. Malformed-image send — iBoot rejects it; on some builds the
 *      error path drops to DFU instead of staying in recovery.
 *   3. Interactive guided entry with live countdown + USB polling,
 *      so the user gets real-time feedback during the button combo.
 *
 * None of these strategies touch user data. iBoot and DFU operate in
 * the boot chain, completely separate from NAND user partitions.
 *
 * Normal mode → recovery is handled by ideviceenterrecovery.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <libusb.h>
#include <libirecovery.h>

#include "device/dfu_enter.h"
#include "device/usb_dfu.h"
#include "util/log.h"

#define DFU_POLL_TIMEOUT  60
#define RECOVERY_TIMEOUT  30

/* Device class for DFU button instructions */
typedef enum {
    DFU_BTN_HOME,       /* A5-A9: Power + Home */
    DFU_BTN_VOLUME,     /* A10+:  Side + Volume Down */
    DFU_BTN_UNKNOWN
} dfu_btn_class_t;

/* ------------------------------------------------------------------ */
/* USB scanning helpers                                                */
/* ------------------------------------------------------------------ */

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
        usleep(250000);  /* 250 ms — fast enough for interactive feedback */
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

/* ------------------------------------------------------------------ */
/* Strategy 1: USB bus reset from recovery via libirecovery            */
/* ------------------------------------------------------------------ */

static int
try_usb_reset_dfu(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;

    log_info("dfu_enter: strategy 1 — USB bus reset from recovery");
    printf("[*] Attempting software DFU entry via USB reset...\n");

    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS) {
        log_debug("dfu_enter: irecv_open failed: %s", irecv_strerror(err));
        return -1;
    }

    irecv_reset(client);
    irecv_close(client);

    sleep(3);

    if (poll_for_dfu(5) == 0) {
        printf("[+] USB reset triggered DFU entry!\n\n");
        return 0;
    }

    log_debug("dfu_enter: USB reset did not trigger DFU");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Strategy 2: Malformed image send — iBoot error path may drop to DFU */
/* ------------------------------------------------------------------ */

static int
try_bad_image_dfu(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    unsigned char garbage[64];

    log_info("dfu_enter: strategy 2 — malformed image send");
    printf("[*] Attempting DFU entry via iBoot image abort...\n");

    /* Wait for recovery to re-enumerate after the USB reset */
    if (!dfu_find_recovery_device()) {
        if (poll_for_recovery(8) != 0) {
            log_debug("dfu_enter: device not in recovery for strategy 2");
            return -1;
        }
    }

    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS) {
        log_debug("dfu_enter: irecv_open failed: %s", irecv_strerror(err));
        return -1;
    }

    /*
     * Send a garbage payload as an "image". iBoot validates the Image4
     * header, finds it invalid, and enters its error path.  On some
     * iBoot builds (particularly A10/A11) the error path falls through
     * to DFU instead of looping back to recovery.  This is safe — no
     * data is written anywhere.
     */
    memset(garbage, 0xAA, sizeof(garbage));
    irecv_send_buffer(client, garbage, sizeof(garbage), 0);

    /* Follow up with a USB reset to push it over the edge */
    irecv_reset(client);
    irecv_close(client);

    sleep(3);

    if (poll_for_dfu(5) == 0) {
        printf("[+] Image abort triggered DFU entry!\n\n");
        return 0;
    }

    log_debug("dfu_enter: bad image did not trigger DFU");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Strategy 3: Interactive guided DFU entry with countdown             */
/* ------------------------------------------------------------------ */

static dfu_btn_class_t
detect_button_class(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    const struct irecv_device_info *info;
    unsigned int cpid = 0;

    /* Wait for recovery to come back (may have been reset by earlier strategies) */
    if (!dfu_find_recovery_device())
        poll_for_recovery(8);

    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS)
        return DFU_BTN_UNKNOWN;

    info = irecv_get_device_info(client);
    if (info)
        cpid = info->cpid;
    irecv_close(client);

    if (cpid == 0)
        return DFU_BTN_UNKNOWN;

    /* A10 (0x8010) and later use volume buttons; A9 and below use Home */
    if (cpid >= 0x8010)
        return DFU_BTN_VOLUME;
    return DFU_BTN_HOME;
}

static void
print_phase(const char *msg __attribute__((unused)),
            int secs_total, int secs_elapsed)
{
    int bar_width = 30;
    int filled = (secs_elapsed * bar_width) / secs_total;
    int i;

    if (filled > bar_width) filled = bar_width;

    printf("\r    [");
    for (i = 0; i < bar_width; i++)
        printf("%s", i < filled ? "#" : ".");
    printf("] %d.0s / %d.0s  ", secs_elapsed, secs_total);
    fflush(stdout);
}

static int
guided_dfu_volume_buttons(void)
{
    int phase1_secs = 5;
    int phase2_secs = 10;
    int s;

    printf("\n");
    printf("=== Guided DFU Entry (iPhone 7 / 8 / X) ===\n\n");
    printf("  Get ready. Follow the timing below exactly.\n\n");

    /* Phase 1: Both buttons */
    printf("  >>> Hold  SIDE + VOLUME DOWN  now! <<<\n");
    for (s = 0; s <= phase1_secs; s++) {
        if (poll_for_dfu(0) == 0)
            return 0;
        print_phase("hold both", phase1_secs, s);
        if (s < phase1_secs)
            sleep(1);
    }
    printf("\n\n");

    /* Phase 2: Release Side, keep Volume Down */
    printf("  >>> Release SIDE — keep holding VOLUME DOWN <<<\n");
    for (s = 0; s <= phase2_secs; s++) {
        if (poll_for_dfu(0) == 0)
            return 0;
        print_phase("vol down only", phase2_secs, s);
        if (s < phase2_secs)
            sleep(1);
    }
    printf("\n\n");

    return -1;
}

static int
guided_dfu_home_button(void)
{
    int phase1_secs = 10;
    int phase2_secs = 8;
    int s;

    printf("\n");
    printf("=== Guided DFU Entry (iPhone 6s and older) ===\n\n");
    printf("  Get ready. Follow the timing below exactly.\n\n");

    /* Phase 1: Both buttons */
    printf("  >>> Hold  POWER + HOME  now! <<<\n");
    for (s = 0; s <= phase1_secs; s++) {
        if (poll_for_dfu(0) == 0)
            return 0;
        print_phase("hold both", phase1_secs, s);
        if (s < phase1_secs)
            sleep(1);
    }
    printf("\n\n");

    /* Phase 2: Release Power, keep Home */
    printf("  >>> Release POWER — keep holding HOME <<<\n");
    for (s = 0; s <= phase2_secs; s++) {
        if (poll_for_dfu(0) == 0)
            return 0;
        print_phase("home only", phase2_secs, s);
        if (s < phase2_secs)
            sleep(1);
    }
    printf("\n\n");

    return -1;
}

static int
try_guided_dfu_entry(void)
{
    int attempt;
    dfu_btn_class_t btn = detect_button_class();

    log_info("dfu_enter: strategy 3 — interactive guided entry (btn=%d)", btn);

    for (attempt = 0; attempt < 3; attempt++) {
        int rc;

        if (attempt > 0) {
            printf("[*] Attempt %d/3 — let's try again.\n", attempt + 1);
            printf("[*] Make sure the screen is OFF (hold Side to power off first).\n\n");
            sleep(3);
        }

        if (btn == DFU_BTN_HOME)
            rc = guided_dfu_home_button();
        else
            rc = guided_dfu_volume_buttons();

        if (rc == 0) {
            printf("[+] DFU device detected!\n\n");
            return 0;
        }

        printf("[-] DFU not detected.");
        if (attempt < 2) {
            printf(" If you saw the Apple logo, you held too long.\n");
            printf("    The screen must stay completely BLACK.\n\n");
        } else {
            printf("\n");
        }
    }

    return -1;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int
dfu_enter_from_recovery(void)
{
    log_info("dfu_enter: device in recovery mode — attempting DFU entry");

    /* Strategy 1: USB bus reset */
    if (try_usb_reset_dfu() == 0)
        return 0;

    /* Strategy 2: Malformed image to crash iBoot into DFU */
    if (try_bad_image_dfu() == 0)
        return 0;

    /* Strategy 3: Interactive guided entry with countdown */
    printf("\n[*] Software methods didn't trigger DFU on this device.\n");
    printf("[*] Starting guided DFU entry — follow the countdown.\n");
    return try_guided_dfu_entry();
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

    log_info("dfu_enter: device in recovery mode — starting DFU entry");
    sleep(2);

    return dfu_enter_from_recovery();
}
