/*
 * dl165_ctl_srv.c — Tiny localhost USB mode-switch helper for rooted Android.
 *
 * Why this exists:
 *   Normal Android apps cannot write directly to USB gadget sysfs/configfs
 *   files or mount FunctionFS. Instead of requiring an app to shell out to
 *   `su` on every tap, `init` or a Magisk/KernelSU `service.sh` launches this
 *   small (~12 KB) root daemon on boot.
 *
 *   It does NOT change USB on boot — it sleeps in `accept()` on loopback
 *   `127.0.0.1:5566` (0% CPU while idle) and accepts fixed allowlisted commands
 *   from `com.firehd10.dl165`:
 *     - "udl"              -> switch USB to DisplayLink DL-165 (`17e9:02ee`)
 *     - "gud"              -> switch USB to mainline Linux GUD (`1d50:614d`)
 *     - "test"             -> switch USB to safe test VID:PID (`1d6b:0165`)
 *     - "adb"              -> stop `dl165d` and restore stock USB ADB
 *     - "orient_landscape" -> set landscape orientation, restart daemon if active
 *     - "orient_portrait"  -> set portrait orientation, restart daemon if active
 *     - "res_1280x800"     -> set 1280x800 preferred resolution
 *     - "res_1600x900"     -> set 1600x900 preferred resolution
 *     - "res_1920x1080"    -> set 1920x1080 preferred resolution
 *     - "res_1920x1200"    -> set 1920x1200 preferred resolution
 *     - "status"           -> reply "OK <mode> <orient> <res>"
 *
 * Usage:
 *   dl165_ctl_srv [--script /path/to/dl165_ctl.sh]
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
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
#define DEFAULT_CTL_SCRIPT "/vendor/bin/dl165_ctl.sh"
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define ORIENT_FILE "/data/local/tmp/dl165_orient"
#define RES_FILE "/data/local/tmp/dl165_res"

static volatile sig_atomic_t g_running = 1;
static char g_ctl_script[PATH_MAX] = DEFAULT_CTL_SCRIPT;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

/* Read the first line of a sysfs/configfs/state file into `buf` (trimmed). */
static void read_text_line(const char *path, char *buf, size_t cap)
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

/* Strip an optional leading "0x" / "0X" prefix (ConfigFS uses "0x17e9"). */
static const char *strip_0x(const char *s)
{
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        return s + 2;
    }
    return s;
}

/* Detect the currently active USB gadget mode (ConfigFS first, then android_usb). */
static const char *detect_current_mode(void)
{
    static const char *const vid_paths[] = {
        "/config/usb_gadget/g1/idVendor",
        "/sys/kernel/config/usb_gadget/g1/idVendor",
        "/sys/class/android_usb/android0/idVendor",
    };
    static const char *const pid_paths[] = {
        "/config/usb_gadget/g1/idProduct",
        "/sys/kernel/config/usb_gadget/g1/idProduct",
        "/sys/class/android_usb/android0/idProduct",
    };

    char vid[32];
    char pid[32];
    vid[0] = '\0';
    pid[0] = '\0';

    for (size_t i = 0U; i < sizeof(vid_paths) / sizeof(vid_paths[0]); i++) {
        read_text_line(vid_paths[i], vid, sizeof(vid));
        read_text_line(pid_paths[i], pid, sizeof(pid));
        if (vid[0] != '\0' && pid[0] != '\0') {
            break;
        }
    }

    const char *v = strip_0x(vid);
    const char *p = strip_0x(pid);
    if (strcasecmp(v, "17e9") == 0 && strcasecmp(p, "02ee") == 0) {
        return "udl";
    }
    if (strcasecmp(v, "1d50") == 0 && strcasecmp(p, "614d") == 0) {
        return "gud";
    }
    if (strcasecmp(v, "1d6b") == 0 && strcasecmp(p, "0165") == 0) {
        return "test";
    }
    return "adb";
}

/* Read the persisted EDID orientation preference ("portrait" or "landscape"). */
static const char *detect_current_orient(void)
{
    char orient[32];
    read_text_line(ORIENT_FILE, orient, sizeof(orient));
    if (strcmp(orient, "portrait") == 0) {
        return "portrait";
    }
    return "landscape";
}

/* Read the persisted preferred resolution preset (default "1280x800"). */
static const char *detect_current_res(void)
{
    char res[32];
    read_text_line(RES_FILE, res, sizeof(res));
    if (strcmp(res, "1280x800") == 0 ||
        strcmp(res, "1600x900") == 0 ||
        strcmp(res, "1920x1080") == 0 ||
        strcmp(res, "1920x1200") == 0) {
        if (strcmp(res, "1600x900") == 0) return "1600x900";
        if (strcmp(res, "1920x1080") == 0) return "1920x1080";
        if (strcmp(res, "1920x1200") == 0) return "1920x1200";
    }
    return "1280x800";
}

/* Resolve a sibling `dl165_ctl.sh` next to `/proc/self/exe`, falling back to /vendor/bin. */
static void resolve_default_script(void)
{
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1U);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            char candidate[PATH_MAX];
            int len = snprintf(candidate, sizeof(candidate), "%s/dl165_ctl.sh", exe);
            if (len > 0 && (size_t)len < sizeof(candidate) && access(candidate, X_OK) == 0) {
                memcpy(g_ctl_script, candidate, (size_t)len + 1U);
                return;
            }
        }
    }
    snprintf(g_ctl_script, sizeof(g_ctl_script), "%s", DEFAULT_CTL_SCRIPT);
}

static bool is_allowed_cmd(const char *cmd)
{
    return strcmp(cmd, "udl") == 0 ||
           strcmp(cmd, "gud") == 0 ||
           strcmp(cmd, "test") == 0 ||
           strcmp(cmd, "adb") == 0 ||
           strcmp(cmd, "orient_landscape") == 0 ||
           strcmp(cmd, "orient_portrait") == 0 ||
           strcmp(cmd, "res_1280x800") == 0 ||
           strcmp(cmd, "res_1600x900") == 0 ||
           strcmp(cmd, "res_1920x1080") == 0 ||
           strcmp(cmd, "res_1920x1200") == 0;
}

/* Run `g_ctl_script <arg>` directly via fork+exec (no shell injection). */
static int run_ctl_script(const char *arg)
{
    pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execl("/system/bin/sh", "sh", g_ctl_script, arg, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

int main(int argc, char **argv)
{
    resolve_default_script();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--script") == 0 && i + 1 < argc) {
            snprintf(g_ctl_script, sizeof(g_ctl_script), "%s", argv[++i]);
        } else {
            fprintf(stderr, "Usage: %s [--script /path/to/dl165_ctl.sh]\n", argv[0]);
            return 1;
        }
    }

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

    fprintf(stderr, "[dl165_ctl_srv] Listening on 127.0.0.1:%u (script=%s)\n",
            CTL_PORT, g_ctl_script);

    while (g_running) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        char cmd[48];
        ssize_t n = recv(cfd, cmd, sizeof(cmd) - 1U, 0);
        if (n > 0) {
            cmd[n] = '\0';
            while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ')) {
                cmd[--n] = '\0';
            }

            char reply[96];
            if (strcmp(cmd, "status") == 0) {
                snprintf(reply, sizeof(reply), "OK %s %s %s\n",
                         detect_current_mode(),
                         detect_current_orient(),
                         detect_current_res());
            } else if (is_allowed_cmd(cmd)) {
                int rc = run_ctl_script(cmd);
                snprintf(reply, sizeof(reply), "%s %s %s %s\n",
                         (rc == 0) ? "OK" : "ERR",
                         detect_current_mode(),
                         detect_current_orient(),
                         detect_current_res());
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
