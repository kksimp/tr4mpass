/*
 * palera1n.h -- palera1n jailbreak integration for Path A.
 *
 * Replaces the internal checkm8 exploit + ramdisk + jbinit pipeline
 * with an external palera1n invocation.  palera1n handles:
 *   - checkm8 BootROM exploit
 *   - PongoOS upload
 *   - Kernel patchfinder
 *   - Rootless (default) or rootful boot
 *
 * Default is rootless: jailbreak binaries under /var/jb, system
 * partition untouched.  Pass --rootful or set TR4MPASS_ROOTFUL=1
 * for rootful mode (writable rootfs via fakefs).
 *
 * After palera1n boots the device, SSH is available on device port 44
 * (dropbear) via iproxy tunneling.
 */

#ifndef PALERA1N_H
#define PALERA1N_H

#include "device/device.h"

/*
 * palera1n_find -- Locate the palera1n binary.
 * Checks PATH, /usr/local/bin, /opt/homebrew/bin.
 * Returns a static pointer to the path, or NULL if not found.
 */
const char *palera1n_find(void);

/*
 * palera1n_jailbreak -- Run palera1n to jailbreak the device.
 *
 * Default: rootless (--cli only).  With TR4MPASS_ROOTFUL=1 (set by
 * the --rootful CLI flag): rootful with fakefs.  If fakefs has not
 * been set up yet, runs --setup-fakefs first, waits for reboot, then
 * boots rootful.  Blocks until the device has booted into jailbroken
 * iOS.
 *
 * Returns 0 on success, -1 on failure.
 */
int palera1n_jailbreak(device_info_t *dev);

/*
 * palera1n_start_iproxy -- Start an iproxy tunnel for SSH access.
 *
 * Forks iproxy to forward local_port -> device_port over usbmuxd.
 * The PID is stored internally for cleanup.  Default: 2222 -> 44.
 *
 * Returns 0 on success, -1 on failure.
 */
int palera1n_start_iproxy(int local_port, int device_port);

/*
 * palera1n_stop_iproxy -- Kill the iproxy tunnel started above.
 */
void palera1n_stop_iproxy(void);

/*
 * palera1n_wait_boot -- Wait for the device to appear in normal mode
 * (usbmuxd visible) after palera1n boots it.
 *
 * Returns 0 when device is detected, -1 on timeout.
 */
int palera1n_wait_boot(int timeout_sec);

#endif /* PALERA1N_H */
