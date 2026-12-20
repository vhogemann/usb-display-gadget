/*
 * dl165_ctl_srv.c — Tiny localhost USB mode-switch helper for Fire HD 10 (suez).
 *
 * Why this exists:
 *   On LineageOS 18.1, normal Android apps cannot write directly to
 *   `/sys/class/android_usb/android0/ (sysfs files)` or mount FunctionFS. Instead of
 *   installing a general-purpose `su` binary, Android `init` launches this
 *   small (~15 KB) root daemon on boot via `/vendor/etc/init/dl165.rc`.
 *
 *   It does NOT change USB on boot — it simply sleeps in `accept()` on
 *   `127.0.0.1:5566` (loopback only, 0% CPU while idle) and accepts fixed
 *   allowlisted commands from `com.firehd10.dl165`:
 *     - "udl"              -> switch USB to real DisplayLink DL-165 (`17e9:02ee`)
 *     - "gud"              -> switch USB to mainline Linux GUD (`1d50:614d`)
 *     - "test"             -> switch USB to safe test VID:PID (`1d6b:0165`)
 *     - "adb"              -> stop `dl165d` and restore stock Amazon USB ADB (`1949:0288`)
 *     - "orient_landscape" -> set landscape EDID (`1280x800`), restart daemon if active
 *     - "orient_portrait"  -> set portrait EDID (`800x1280`), restart daemon if active
 *     - "status"           -> return current USB mode and orientation ("OK <mode> <orient>")
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CTL_PORT 5566U
#define CTL_SCRIPT "/vendor/bin/dl165_ctl.sh"
#define ORIENT_FILE "/data/local/tmp/dl165_orient"

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

/* Read the first line of a sysfs file into `buf` (trimmed). */
static void read_sysfs_line(const char *path, char *buf, size_t cap)
{
    buf[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    if (fgets(buf, (int)cap, f)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
            buf[--n] = '\0';
        }
    }
    fclose(f);
}

/* Detect the currently active USB gadget mode from sysfs. */
static const char *detect_current_mode(void)
{
    char vid[32];
    char pid[32];
    read_sysfs_line("/sys/class/android_usb/android0/idVendor", vid, sizeof(vid));
    read_sysfs_line("/sys/class/android_usb/android0/idProduct", pid, sizeof(pid));

    if (strcasecmp(vid, "17e9") == 0 && strcasecmp(pid, "02ee") == 0) {
        return "udl";
    }
    if (strcasecmp(vid, "1d50") == 0 && strcasecmp(pid, "614d") == 0) {
        return "gud";
    }
    if (strcasecmp(vid, "1d6b") == 0 && strcasecmp(pid, "0165") == 0) {
        return "test";
    }
    return "adb";
}

/* Read the persisted EDID orientation preference ("portrait" or "landscape"). */
static const char *detect_current_orient(void)
{
    char orient[32];
    read_sysfs_line(ORIENT_FILE, orient, sizeof(orient));
    if (strcmp(orient, "portrait") == 0) {
        return "portrait";
    }
    return "landscape";
}

/* Run `/vendor/bin/dl165_ctl.sh <arg>` directly via fork+exec (no shell injection). */
static int run_ctl_script(const char *arg)
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execl("/system/bin/sh", "sh", CTL_SCRIPT, arg, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

int main(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("[dl165_ctl_srv] socket");
        return 1;
    }

    int one = 1;
    (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)CTL_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[dl165_ctl_srv] bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 4) < 0) {
        perror("[dl165_ctl_srv] listen");
        close(srv);
        return 1;
    }

    fprintf(stderr, "[dl165_ctl_srv] Listening on 127.0.0.1:%u\n", CTL_PORT);

    while (g_running) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        char cmd[32];
        ssize_t n = recv(cfd, cmd, sizeof(cmd) - 1U, 0);
        if (n > 0) {
            cmd[n] = '\0';
            while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
                cmd[--n] = '\0';
            }

            char reply[64];
            if (strcmp(cmd, "status") == 0) {
                snprintf(reply, sizeof(reply), "OK %s %s\n",
                         detect_current_mode(), detect_current_orient());
            } else if (strcmp(cmd, "udl") == 0 ||
                       strcmp(cmd, "gud") == 0 ||
                       strcmp(cmd, "test") == 0 ||
                       strcmp(cmd, "adb") == 0 ||
                       strcmp(cmd, "orient_landscape") == 0 ||
                       strcmp(cmd, "orient_portrait") == 0) {
                int rc = run_ctl_script(cmd);
                snprintf(reply, sizeof(reply), "%s %s %s\n",
                         (rc == 0) ? "OK" : "ERR",
                         detect_current_mode(), detect_current_orient());
            } else {
                snprintf(reply, sizeof(reply), "ERR unknown\n");
            }
            (void)send(cfd, reply, strlen(reply), MSG_NOSIGNAL);
        }
        close(cfd);
    }

    close(srv);
    return 0;
}
