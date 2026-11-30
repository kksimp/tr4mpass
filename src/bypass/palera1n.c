/*
 * palera1n.c -- palera1n jailbreak wrapper for Path A.
 *
 * Shells out to the palera1n binary for the checkm8 exploit, PongoOS,
 * and kernel patching.  Default is rootless (jailbreak binaries under
 * /var/jb, system partition untouched).  Pass --rootful or set
 * TR4MPASS_ROOTFUL=1 for rootful mode (writable rootfs via fakefs).
 *
 * After palera1n finishes, starts an iproxy tunnel so the SSH-based
 * activation bypass can proceed.
 */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bypass/palera1n.h"
#include "util/log.h"

#define PALERA1N_BOOT_TIMEOUT  180   /* seconds to wait for boot */
#define PALERA1N_IPROXY_PORT   2222
#define PALERA1N_DEVICE_SSH    44    /* dropbear on palera1n */

static pid_t  g_iproxy_pid;
static char   g_palera1n_path[512];

/* ------------------------------------------------------------------ */
/* Binary discovery                                                    */
/* ------------------------------------------------------------------ */

static int
file_is_executable(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return 0;
    return S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR);
}

const char *
palera1n_find(void)
{
    const char *env;
    static const char *search[] = {
        "/usr/local/bin/palera1n",
        "/opt/homebrew/bin/palera1n",
        NULL
    };

    /* Honour explicit override */
    env = getenv("TR4MPASS_PALERA1N");
    if (env && env[0] != '\0') {
        if (file_is_executable(env)) {
            snprintf(g_palera1n_path, sizeof(g_palera1n_path), "%s", env);
            return g_palera1n_path;
        }
        log_error("palera1n: TR4MPASS_PALERA1N=%s is not executable", env);
        return NULL;
    }

    /* Check PATH via which(1) */
    {
        FILE *fp = popen("which palera1n 2>/dev/null", "r");
        if (fp) {
            char buf[512] = {0};
            if (fgets(buf, sizeof(buf) - 1, fp)) {
                size_t n = strlen(buf);
                if (n > 0 && buf[n - 1] == '\n')
                    buf[n - 1] = '\0';
                if (file_is_executable(buf)) {
                    pclose(fp);
                    snprintf(g_palera1n_path, sizeof(g_palera1n_path),
                             "%s", buf);
                    return g_palera1n_path;
                }
            }
            pclose(fp);
        }
    }

    /* Fallback well-known locations */
    for (int i = 0; search[i]; i++) {
        if (file_is_executable(search[i])) {
            snprintf(g_palera1n_path, sizeof(g_palera1n_path),
                     "%s", search[i]);
            return g_palera1n_path;
        }
    }

    log_error("palera1n: binary not found (install it or set "
              "TR4MPASS_PALERA1N)");
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Subprocess helper                                                   */
/* ------------------------------------------------------------------ */

static int
run_palera1n(const char *binary, const char **argv)
{
    pid_t pid;
    int status;

    log_info("palera1n: exec: %s %s %s %s",
             binary,
             argv[1] ? argv[1] : "",
             argv[2] ? argv[2] : "",
             argv[3] ? argv[3] : "");

    pid = fork();
    if (pid < 0) {
        log_error("palera1n: fork failed: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* child */
        execvp(binary, (char *const *)argv);
        _exit(127);
    }

    /* parent */
    if (waitpid(pid, &status, 0) < 0) {
        log_error("palera1n: waitpid failed: %s", strerror(errno));
        return -1;
    }

    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            log_info("palera1n: exited successfully");
            return 0;
        }
        log_warn("palera1n: exited with code %d", code);
        return code;
    }

    if (WIFSIGNALED(status)) {
        log_error("palera1n: killed by signal %d", WTERMSIG(status));
        return -1;
    }

    return -1;
}

/* ------------------------------------------------------------------ */
/* Boot detection                                                      */
/* ------------------------------------------------------------------ */

int
palera1n_wait_boot(int timeout_sec)
{
    time_t start = time(NULL);

    log_info("palera1n: waiting for device to boot (timeout %ds)",
             timeout_sec);

    for (;;) {
        /*
         * idevice_id -l lists devices visible via usbmuxd.  A non-
         * empty output means the device has booted into the OS and
         * lockdownd is responding.
         */
        FILE *fp = popen("idevice_id -l 2>/dev/null", "r");
        if (fp) {
            char buf[128] = {0};
            int found = 0;
            if (fgets(buf, sizeof(buf) - 1, fp) && buf[0] != '\0')
                found = 1;
            pclose(fp);
            if (found) {
                log_info("palera1n: device visible via usbmuxd");
                return 0;
            }
        }

        if ((long)(time(NULL) - start) >= (long)timeout_sec) {
            log_error("palera1n: device did not appear within %ds",
                      timeout_sec);
            return -1;
        }
        sleep(3);
    }
}

/* ------------------------------------------------------------------ */
/* iproxy management                                                   */
/* ------------------------------------------------------------------ */

int
palera1n_start_iproxy(int local_port, int device_port)
{
    pid_t pid;
    char lp[16], dp[16];

    snprintf(lp, sizeof(lp), "%d", local_port);
    snprintf(dp, sizeof(dp), "%d", device_port);

    log_info("palera1n: starting iproxy %s %s", lp, dp);

    pid = fork();
    if (pid < 0) {
        log_error("palera1n: fork(iproxy) failed: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* child: redirect output to /dev/null */
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        execlp("iproxy", "iproxy", lp, dp, (char *)NULL);
        _exit(127);
    }

    g_iproxy_pid = pid;
    usleep(500000); /* let iproxy bind */

    /* Verify it's still running */
    if (waitpid(pid, NULL, WNOHANG) != 0) {
        log_error("palera1n: iproxy exited immediately (not installed?)");
        g_iproxy_pid = 0;
        return -1;
    }

    log_info("palera1n: iproxy running (pid %d, %s -> %s)",
             (int)pid, lp, dp);
    return 0;
}

void
palera1n_stop_iproxy(void)
{
    if (g_iproxy_pid > 0) {
        log_info("palera1n: stopping iproxy (pid %d)", (int)g_iproxy_pid);
        kill(g_iproxy_pid, SIGTERM);
        waitpid(g_iproxy_pid, NULL, 0);
        g_iproxy_pid = 0;
    }
}

/* ------------------------------------------------------------------ */
/* Main jailbreak entry point                                          */
/* ------------------------------------------------------------------ */

static int
is_rootful_mode(void)
{
    const char *v = getenv("TR4MPASS_ROOTFUL");
    return (v && v[0] == '1');
}

static int
wait_dfu_reentry(void)
{
    int dfu_wait;
    for (dfu_wait = 0; dfu_wait < 120; dfu_wait += 3) {
        FILE *fp = popen(
            "irecovery -q 2>/dev/null | grep -q '^MODE: DFU'",
            "r");
        if (fp) {
            int rc = pclose(fp);
            if (WIFEXITED(rc) && WEXITSTATUS(rc) == 0) {
                log_info("palera1n: device re-entered DFU");
                return 0;
            }
        }
        if (dfu_wait >= 117) {
            log_error("palera1n: DFU re-entry timeout");
            return -1;
        }
        sleep(3);
    }
    return -1;
}

static int
jailbreak_rootful(const char *binary)
{
    int ret;

    const char *argv_boot[] = {
        binary, "--rootful", "--cli", NULL
    };
    ret = run_palera1n(binary, argv_boot);

    if (ret != 0) {
        log_info("palera1n: rootful boot failed (ret=%d), "
                 "attempting fakefs setup...", ret);

        const char *argv_setup[] = {
            binary, "--rootful", "--setup-fakefs", "--cli", NULL
        };
        ret = run_palera1n(binary, argv_setup);
        if (ret != 0) {
            log_error("palera1n: fakefs setup failed (ret=%d)", ret);
            return -1;
        }

        log_info("palera1n: fakefs created, device will reboot");
        log_info("palera1n: >>> Please put the device back into DFU "
                 "mode <<<");
        sleep(10);

        if (wait_dfu_reentry() != 0)
            return -1;

        const char *argv_boot2[] = {
            binary, "--rootful", "--cli", NULL
        };
        ret = run_palera1n(binary, argv_boot2);
        if (ret != 0) {
            log_error("palera1n: rootful boot failed after fakefs "
                      "setup (ret=%d)", ret);
            return -1;
        }
    }

    return 0;
}

static int
jailbreak_rootless(const char *binary)
{
    const char *argv_boot[] = {
        binary, "--cli", NULL
    };
    int ret = run_palera1n(binary, argv_boot);
    if (ret != 0) {
        log_error("palera1n: rootless boot failed (ret=%d)", ret);
        return -1;
    }
    return 0;
}

int
palera1n_jailbreak(device_info_t *dev)
{
    const char *binary;
    int rootful;
    int ret;

    (void)dev;

    binary = palera1n_find();
    if (!binary)
        return -1;

    rootful = is_rootful_mode();
    log_info("palera1n: mode = %s", rootful ? "rootful" : "rootless");

    ret = rootful ? jailbreak_rootful(binary) : jailbreak_rootless(binary);
    if (ret != 0)
        return -1;

    /* Wait for the device to boot into jailbroken iOS */
    if (palera1n_wait_boot(PALERA1N_BOOT_TIMEOUT) != 0) {
        log_error("palera1n: device did not boot after jailbreak");
        return -1;
    }

    /* Start iproxy tunnel for SSH access */
    if (palera1n_start_iproxy(PALERA1N_IPROXY_PORT,
                              PALERA1N_DEVICE_SSH) != 0) {
        log_error("palera1n: failed to start SSH tunnel");
        return -1;
    }

    /* Wait for SSH to respond through the tunnel */
    {
        int ssh_port = PALERA1N_IPROXY_PORT;
        const char *port_env = getenv("TR4MPASS_SSH_PORT");
        if (port_env && port_env[0] != '\0') {
            int p = atoi(port_env);
            if (p > 0 && p < 65536) ssh_port = p;
        }

        extern int path_a_ramdisk_poll_ssh(int port, int timeout_sec);
        if (path_a_ramdisk_poll_ssh(ssh_port, 60) != 0) {
            log_error("palera1n: SSH not reachable after boot");
            palera1n_stop_iproxy();
            return -1;
        }
    }

    log_info("palera1n: device jailbroken and SSH ready (%s)",
             rootful ? "rootful" : "rootless");
    return 0;
}
