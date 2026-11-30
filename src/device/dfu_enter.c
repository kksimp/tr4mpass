/*
 * dfu_enter.c -- Automated DFU mode entry.
 *
 * Four strategies, tried in order:
 *   1. USB bus reset from recovery (libirecovery) — sometimes triggers
 *      DFU on checkm8-vulnerable SoCs (A5-A11).
 *   2. Malformed-image send — iBoot rejects it; on some builds the
 *      error path drops to DFU instead of staying in recovery.
 *   3. Reboot-assisted DFU — exit recovery via libirecovery reboot,
 *      then guide button combo during the BootROM stage where the DFU
 *      timing window is clean (the key insight: from recovery mode,
 *      Side+VolDown triggers a force restart, NOT DFU entry; rebooting
 *      first puts the device through the BootROM where the combo works).
 *   4. Force-restart DFU — from recovery, force-restart with the
 *      buttons, then DFU timing from the restart point.
 *
 * None of these strategies touch user data. iBoot and DFU operate in
 * the boot chain, completely separate from NAND user partitions.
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
check_dfu_now(void)
{
    libusb_device_handle *handle = NULL;
    uint8_t iserial = 0;

    if (usb_dfu_find(&handle, &iserial) == 0) {
        usb_dfu_close(handle);
        return 1;
    }
    return 0;
}

static int
poll_for_dfu(int timeout_sec)
{
    time_t start = time(NULL);

    while ((long)(time(NULL) - start) < (long)timeout_sec) {
        if (check_dfu_now())
            return 0;
        usleep(250000);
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

/* Wait for device to DISCONNECT from USB (recovery gone). */
static int
wait_for_disconnect(int timeout_sec)
{
    time_t start = time(NULL);

    while ((long)(time(NULL) - start) < (long)timeout_sec) {
        if (!dfu_find_recovery_device() && !check_dfu_now())
            return 0;
        usleep(250000);
    }
    return -1;
}

static void
print_bar(int total, int elapsed)
{
    int w = 30;
    int f = total > 0 ? (elapsed * w) / total : 0;
    int i;

    if (f > w) f = w;
    printf("\r    [");
    for (i = 0; i < w; i++)
        printf("%s", i < f ? "#" : ".");
    printf("] %ds / %ds  ", elapsed, total);
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* Chip detection from recovery                                        */
/* ------------------------------------------------------------------ */

static dfu_btn_class_t
detect_button_class(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    const struct irecv_device_info *info;
    unsigned int cpid = 0;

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

    if (cpid >= 0x8010)
        return DFU_BTN_VOLUME;
    return DFU_BTN_HOME;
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
/* Strategy 2: Malformed image send                                    */
/* ------------------------------------------------------------------ */

static int
try_bad_image_dfu(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    unsigned char garbage[64];

    log_info("dfu_enter: strategy 2 — malformed image send");
    printf("[*] Attempting DFU entry via iBoot image abort...\n");

    if (!dfu_find_recovery_device()) {
        if (poll_for_recovery(8) != 0)
            return -1;
    }

    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS)
        return -1;

    memset(garbage, 0xAA, sizeof(garbage));
    irecv_send_buffer(client, garbage, sizeof(garbage), 0);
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
/* Strategy 3: Reboot-assisted DFU                                     */
/*                                                                     */
/* From recovery, Side+VolDown is a force restart — not DFU. We fix    */
/* this by rebooting the device via libirecovery so it goes through    */
/* BootROM, where the DFU button combo is properly recognized.         */
/* ------------------------------------------------------------------ */

static int
try_reboot_assisted_dfu_volume(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    int s;

    printf("\n");
    printf("=== Reboot-Assisted DFU Entry (iPhone 7 / 8 / X) ===\n\n");
    printf("  We will reboot the device via USB. Hold the DFU button\n");
    printf("  combo BEFORE the reboot so BootROM catches it.\n\n");
    printf("  >>> Get your fingers on SIDE + VOLUME DOWN <<<\n");
    printf("  >>> Press and HOLD both buttons NOW <<<\n\n");

    /* Give the user 3 seconds to position hands */
    printf("  Rebooting in: ");
    for (s = 3; s > 0; s--) {
        printf("%d... ", s);
        fflush(stdout);
        sleep(1);
    }
    printf("GO!\n\n");

    /* Trigger reboot from recovery */
    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS) {
        log_debug("dfu_enter: irecv_open failed for reboot");
        return -1;
    }

    irecv_send_command(client, "reboot");
    irecv_close(client);

    /* Wait for USB disconnect (device is rebooting) */
    printf("  [*] Reboot sent — keep holding SIDE + VOLUME DOWN!\n");
    wait_for_disconnect(5);

    printf("  [*] Device rebooting — keep holding both buttons!\n\n");

    /* Phase 1: Hold both for ~5s from reboot.
     * BootROM runs within ~1s of reboot. We count 5s from the
     * reboot command, so the user has held both buttons through
     * the entire BootROM window. */
    printf("  >>> Keep holding SIDE + VOLUME DOWN <<<\n");
    for (s = 1; s <= 5; s++) {
        if (check_dfu_now()) goto found;
        print_bar(5, s);
        sleep(1);
    }
    printf("\n\n");

    /* Phase 2: Release Side, keep Volume Down */
    printf("  >>> Release SIDE — keep holding VOLUME DOWN <<<\n");
    for (s = 1; s <= 10; s++) {
        if (check_dfu_now()) goto found;
        print_bar(10, s);
        sleep(1);
    }
    printf("\n\n");

    /* Final check with a few extra seconds */
    if (poll_for_dfu(3) == 0) goto found;

    return -1;

found:
    printf("\r    [##############################] DONE!              \n");
    printf("\n  [+] DFU device detected!\n\n");
    return 0;
}

static int
try_reboot_assisted_dfu_home(void)
{
    irecv_client_t client = NULL;
    irecv_error_t err;
    int s;

    printf("\n");
    printf("=== Reboot-Assisted DFU Entry (iPhone 6s and older) ===\n\n");
    printf("  We will reboot the device via USB. Hold the DFU button\n");
    printf("  combo BEFORE the reboot so BootROM catches it.\n\n");
    printf("  >>> Get your fingers on POWER + HOME <<<\n");
    printf("  >>> Press and HOLD both buttons NOW <<<\n\n");

    printf("  Rebooting in: ");
    for (s = 3; s > 0; s--) {
        printf("%d... ", s);
        fflush(stdout);
        sleep(1);
    }
    printf("GO!\n\n");

    err = irecv_open_with_ecid(&client, 0);
    if (err != IRECV_E_SUCCESS)
        return -1;

    irecv_send_command(client, "reboot");
    irecv_close(client);

    printf("  [*] Reboot sent — keep holding POWER + HOME!\n");
    wait_for_disconnect(5);
    printf("  [*] Device rebooting — keep holding both buttons!\n\n");

    /* Phase 1: Hold both for ~8s from reboot */
    printf("  >>> Keep holding POWER + HOME <<<\n");
    for (s = 1; s <= 8; s++) {
        if (check_dfu_now()) goto found;
        print_bar(8, s);
        sleep(1);
    }
    printf("\n\n");

    /* Phase 2: Release Power, keep Home */
    printf("  >>> Release POWER — keep holding HOME <<<\n");
    for (s = 1; s <= 8; s++) {
        if (check_dfu_now()) goto found;
        print_bar(8, s);
        sleep(1);
    }
    printf("\n\n");

    if (poll_for_dfu(3) == 0) goto found;
    return -1;

found:
    printf("\r    [##############################] DONE!              \n");
    printf("\n  [+] DFU device detected!\n\n");
    return 0;
}

static int
try_reboot_assisted_dfu(dfu_btn_class_t btn)
{
    int attempt;

    log_info("dfu_enter: strategy 3 — reboot-assisted DFU (btn=%d)", btn);

    for (attempt = 0; attempt < 3; attempt++) {
        int rc;

        if (attempt > 0) {
            printf("[*] Attempt %d/3 — waiting for device to return to recovery...\n",
                   attempt + 1);
            if (poll_for_recovery(20) != 0) {
                printf("[-] Device not in recovery. Plug it back in.\n");
                poll_for_recovery(30);
            }
            printf("[*] Ready. Let's try again.\n\n");
        }

        if (btn == DFU_BTN_HOME)
            rc = try_reboot_assisted_dfu_home();
        else
            rc = try_reboot_assisted_dfu_volume();

        if (rc == 0)
            return 0;

        if (attempt < 2) {
            printf("[-] DFU not detected.\n");
            printf("    Tips: hold the buttons BEFORE the countdown hits GO.\n");
            printf("    Screen must stay completely BLACK — no Apple logo.\n");
            printf("    If you see the logo, release everything and try again.\n\n");
        }
    }

    return -1;
}

/* ------------------------------------------------------------------ */
/* Strategy 4: Force-restart DFU (last resort, manual button timing)   */
/* ------------------------------------------------------------------ */

static int
try_manual_dfu(dfu_btn_class_t btn)
{
    log_info("dfu_enter: strategy 4 — manual DFU instructions");

    printf("\n");
    printf("=== Manual DFU Entry (last resort) ===\n\n");

    if (btn == DFU_BTN_VOLUME) {
        printf("  1. QUICK press Volume Up, then QUICK press Volume Down\n");
        printf("  2. HOLD Side until the screen goes completely black\n");
        printf("  3. AS SOON as screen is black: also hold Volume Down\n");
        printf("     (keep Side held too)\n");
        printf("  4. After 5 seconds: release Side, keep Volume Down\n");
        printf("  5. Hold Volume Down for 10 more seconds\n");
    } else {
        printf("  1. Hold POWER + HOME for 10 seconds\n");
        printf("  2. Release POWER, keep HOME held for 8 seconds\n");
    }

    printf("\n  Screen MUST stay black. Apple logo = try again.\n\n");
    printf("  Waiting for DFU device (60s timeout)...\n");

    if (poll_for_dfu(DFU_POLL_TIMEOUT) == 0) {
        printf("\n[+] DFU device detected!\n\n");
        return 0;
    }

    printf("\n[-] DFU not detected.\n");
    return -1;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int
dfu_enter_from_recovery(void)
{
    dfu_btn_class_t btn;

    log_info("dfu_enter: device in recovery mode — attempting DFU entry");

    /* Detect device type for button instructions */
    btn = detect_button_class();

    /* Strategy 1: USB bus reset (silent, fast) */
    if (try_usb_reset_dfu() == 0)
        return 0;

    /* Strategy 2: Malformed image (silent, fast) */
    if (try_bad_image_dfu() == 0)
        return 0;

    /* Strategy 3: Reboot-assisted DFU with guided countdown */
    printf("\n[*] Software methods didn't trigger DFU automatically.\n");
    printf("[*] Starting reboot-assisted DFU entry.\n");
    printf("[*] This reboots the device and guides you through the\n");
    printf("[*] button combo with precise timing.\n");
    if (try_reboot_assisted_dfu(btn) == 0)
        return 0;

    /* Strategy 4: Manual instructions as last resort */
    printf("\n[*] Reboot-assisted method didn't work either.\n");
    printf("[*] Showing manual DFU instructions — take your time.\n");
    return try_manual_dfu(btn);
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
