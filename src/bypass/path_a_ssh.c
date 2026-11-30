/*
 * path_a_ssh.c -- SSH/SCP jailbreak layer for Path A.
 *
 * After palera1n boots the device, SSH is available on port 44
 * (dropbear), tunneled via iproxy to localhost.
 *
 * Rootful (--rootful): mobileactivationd at /usr/libexec/, backed up.
 * Rootless (default):  patched binary at /var/jb/usr/libexec/.
 *
 * The low-level libssh2 plumbing lives in path_a_ssh_helpers.c.
 */

#include "bypass/path_a_internal.h"
#include "bypass/path_a_ssh_internal.h"
#include "device/device.h"
#include "util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

/*
 * Rootful: mobileactivationd lives at /usr/libexec/mobileactivationd
 * Rootless: jailbreak binaries go under /var/jb, so the override
 *           lives at /var/jb/usr/libexec/mobileactivationd
 */
#define MAD_PATH_ROOTFUL   "/usr/libexec/mobileactivationd"
#define MAD_PATH_ROOTLESS  "/var/jb/usr/libexec/mobileactivationd"

static int
is_rootful_mode(void)
{
    const char *v = getenv("TR4MPASS_ROOTFUL");
    return (v && v[0] == '1');
}

static const char *
mad_remote_path(void)
{
    return is_rootful_mode() ? MAD_PATH_ROOTFUL : MAD_PATH_ROOTLESS;
}

static const char *
env_or(const char *key, const char *fallback)
{
    const char *v = getenv(key);
    return (v && *v) ? v : fallback;
}

static int
env_port_or(const char *key, int fallback)
{
    const char *v = getenv(key);
    if (!v || !*v)
        return fallback;
    return atoi(v);
}

static int
ssh_connect_from_env(ssh_sess_t **sess_out)
{
    const char *host = env_or("TR4MPASS_SSH_HOST", "127.0.0.1");
    const char *user = env_or("TR4MPASS_SSH_USER", "root");
    const char *pw   = env_or("TR4MPASS_SSH_PASSWORD", "alpine");
    int port         = env_port_or("TR4MPASS_SSH_PORT", 2222);
    return ssh_open(sess_out, host, port, user, pw);
}

static int
run_required(ssh_sess_t *sess, const char *label, const char *cmd)
{
    int exit_code = -1;

    log_info("path_a_ssh: exec [%s] %s", label, cmd);
    if (ssh_exec(sess, cmd, &exit_code, NULL, 0) != 0) {
        log_error("path_a_ssh: [%s] transport failure", label);
        return -1;
    }
    if (exit_code != 0) {
        log_error("path_a_ssh: [%s] returned exit=%d", label, exit_code);
        return -1;
    }
    return 0;
}

static int
run_optional(ssh_sess_t *sess, const char *label, const char *cmd)
{
    int exit_code = -1;
    if (ssh_exec(sess, cmd, &exit_code, NULL, 0) != 0) {
        log_warn("path_a_ssh: [%s] transport error (continuing)", label);
        return 0;
    }
    if (exit_code != 0)
        log_warn("path_a_ssh: [%s] exit=%d (continuing)", label, exit_code);
    return 0;
}

/*
 * path_a_jailbreak -- With palera1n, this is a no-op.
 *
 * palera1n already handled the checkm8 exploit, PongoOS, kernel
 * patching, and rootful boot.  The mount + AMFI patch steps that
 * the old ramdisk path needed are unnecessary: fakefs provides a
 * writable rootfs and the kernel is already patched.
 *
 * Kept as a function so the internal header contract is satisfied.
 */
int
path_a_jailbreak(device_info_t *dev)
{
    ssh_sess_t *sess = NULL;

    (void)dev;

    if (ssh_connect_from_env(&sess) != 0) {
        log_error("path_a_ssh: jailbreak: SSH connect/auth failed");
        return -1;
    }

    /* Verify rootfs is writable (palera1n fakefs) */
    run_optional(sess, "rw-check", "touch /tmp/.tr4mpass_rw_check && rm -f /tmp/.tr4mpass_rw_check");

    /* Verify mobileactivationd exists on disk */
    {
        char ls_cmd[256];
        snprintf(ls_cmd, sizeof(ls_cmd), "ls -la %s", mad_remote_path());
        if (run_required(sess, "verify-mad", ls_cmd) != 0) {
            ssh_close(sess);
            return -1;
        }
    }

    ssh_close(sess);
    log_info("path_a_ssh: device is jailbroken and ready (palera1n)");
    return 0;
}

static off_t
file_size_of(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    if (!S_ISREG(st.st_mode))
        return -1;
    return st.st_size;
}

int
path_a_replace_mobileactivationd(device_info_t *dev)
{
    ssh_sess_t *sess = NULL;
    const char *patched;
    char verify_buf[128] = {0};
    int rc = -1;

    (void)dev;

    patched = getenv("TR4MPASS_PATCHED_MAD");
    if (!patched || !*patched) {
        log_error("path_a_ssh: TR4MPASS_PATCHED_MAD is not set");
        return -1;
    }
    if (file_size_of(patched) < 0) {
        log_error("path_a_ssh: patched mad '%s' is missing or not a file",
                  patched);
        return -1;
    }

    if (ssh_connect_from_env(&sess) != 0) {
        log_error("path_a_ssh: replace_mad: SSH connect/auth failed");
        return -1;
    }

    {
        const char *rpath = mad_remote_path();
        char backup_cmd[512], chmod_cmd[512], chown_cmd[512], verify_cmd[512];

        snprintf(backup_cmd, sizeof(backup_cmd), "cp %s %s.bak", rpath, rpath);
        snprintf(chmod_cmd,  sizeof(chmod_cmd),  "chmod 755 %s", rpath);
        snprintf(chown_cmd,  sizeof(chown_cmd),  "chown 0:0 %s", rpath);
        snprintf(verify_cmd, sizeof(verify_cmd),
                 "stat -f '%%Lp %%Su:%%Sg' %s", rpath);

        if (is_rootful_mode()) {
            if (run_required(sess, "backup-mad", backup_cmd) != 0)
                goto done;
        } else {
            run_optional(sess, "mkdir-jb",
                         "mkdir -p /var/jb/usr/libexec");
        }

        log_info("path_a_ssh: SCP upload '%s' -> '%s'", patched, rpath);
        if (ssh_scp_upload(sess, patched, rpath, 0755) != 0) {
            log_error("path_a_ssh: SCP upload of patched mad failed");
            goto done;
        }

        if (run_required(sess, "chmod-mad", chmod_cmd) != 0)
            goto done;
        if (run_required(sess, "chown-mad", chown_cmd) != 0)
            goto done;

        run_optional(sess, "kill-mad", "killall mobileactivationd");

        int exit_code = -1;
        if (ssh_exec(sess, verify_cmd, &exit_code,
                     verify_buf, sizeof(verify_buf)) != 0) {
            log_error("path_a_ssh: verify stat failed (transport)");
            goto done;
        }
        if (exit_code != 0 || strstr(verify_buf, "755") == NULL) {
            log_error("path_a_ssh: mode verification failed: '%s'",
                      verify_buf);
            goto done;
        }
        log_info("path_a_ssh: verified mad stat: %s", verify_buf);
    }

    rc = 0;

done:
    ssh_close(sess);
    return rc;
}
