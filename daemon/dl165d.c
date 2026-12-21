/*
 * dl165d.c — Userspace USB Display FunctionFS Gadget Daemon (`dl165` & `gud`).
 *
 * Thin orchestration entrypoint that wires together:
 *   - `shm_fb.{h,c}`        — POSIX SHM (desktop) / heap (Android) framebuffer
 *   - `tcp_bridge.{h,c}`    — Localhost `:5565` raw/GUD1 bridge to Android app
 *   - `ffs_usb.{h,c}`       — FunctionFS descriptor registration & UDC sysfs
 *   - `backend_dl165.{h,c}` — DisplayLink DL-165 (`udl`) EP0/EP1 runtime
 *   - `backend_gud.{h,c}`   — Generic USB Display (`drm_gud`) EP0/EP1 runtime
 *
 * Usage:
 *   dl165d --demo                                # Animated RGB565 test pattern
 *   dl165d [--proto dl165|gud] --ffs /dev/usb-ffs/dl165 \
 *          [--udc-file PATH --udc UDC_NAME] [--tcp-port PORT] \
 *          [--width W] [--height H] [--verbose]
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <linux/usb/functionfs.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "backend_dl165.h"
#include "backend_gud.h"
#include "daemon_backend.h"
#include "ffs_usb.h"
#include "framebuffer.h"
#include "shm_fb.h"
#include "tcp_bridge.h"

/* Global stop flag flipped by SIGINT/SIGTERM for clean UDC unbinding. */
static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

/*
 * Demo mode (`--demo`): draws a smooth animated color gradient directly into
 * `/dl165_fb` so you can verify `dl165-preview` (SDL2 over Wayland/X11) even
 * without loading `dummy_hcd`.
 */
static int run_demo_mode(dl165_shm_t *shm, dl165_fb_t *fb)
{
    fprintf(stderr, "[dl165d] Running --demo mode (%ux%u). Press Ctrl+C to stop.\n",
            fb->width, fb->height);
    uint32_t tick = 0U;

    while (g_running) {
        for (uint32_t y = 0U; y < fb->height; y++) {
            uint8_t g = (uint8_t)((y * 63U) / fb->height);
            for (uint32_t x = 0U; x < fb->width; x++) {
                uint8_t r = (uint8_t)(((x + tick * 4U) * 31U) / fb->width) & 0x1FU;
                uint8_t b = (uint8_t)((((fb->width - x) + tick * 2U) * 31U) / fb->width) & 0x1FU;
                uint16_t px = (uint16_t)((r << 11) | (g << 5) | b);
                fb->pixels[y * fb->width + x] = px;
            }
        }
        fb->has_dirty = true;
        fb->dirty_x1 = 0U;
        fb->dirty_y1 = 0U;
        fb->dirty_x2 = fb->width;
        fb->dirty_y2 = fb->height;
        daemon_shm_publish(shm, fb);

        tick++;
        struct timespec ts = {0, 33 * 1000 * 1000}; /* ~30 fps */
        nanosleep(&ts, NULL);
    }
    return 0;
}

typedef struct {
    bool        demo_mode;
    bool        verbose;
    bool        is_gud_mode;
    const char *ffs_dir;
    const char *udc_file;
    const char *udc_name;
    uint16_t    tcp_port;
    uint16_t    width;
    uint16_t    height;
} daemon_opts_t;

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s --demo [--width W] [--height H]\n"
            "  %s [--proto dl165|gud] --ffs /dev/usb-ffs/dl165 [--udc-file PATH --udc UDC_NAME] [--tcp-port PORT] [--width W] [--height H] [--verbose]\n",
            prog, prog);
}

static int parse_args(int argc, char **argv, daemon_opts_t *opts)
{
    opts->demo_mode   = false;
    opts->verbose     = false;
    opts->is_gud_mode = false;
    opts->ffs_dir     = "/dev/usb-ffs/dl165";
    opts->udc_file    = NULL;
    opts->udc_name    = NULL;
    opts->tcp_port    = 0U;
    opts->width       = 1280U;
    opts->height      = 800U;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--demo") == 0) {
            opts->demo_mode = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            opts->verbose = true;
        } else if (strcmp(argv[i], "--proto") == 0 && i + 1 < argc) {
            const char *p = argv[++i];
            if (strcmp(p, "dl165") == 0) {
                opts->is_gud_mode = false;
            } else if (strcmp(p, "gud") == 0) {
                opts->is_gud_mode = true;
            } else {
                fprintf(stderr, "[dl165d] Unknown protocol '%s' (expected 'dl165' or 'gud').\n", p);
                print_usage(argv[0]);
                return -1;
            }
        } else if (strcmp(argv[i], "--ffs") == 0 && i + 1 < argc) {
            opts->ffs_dir = argv[++i];
        } else if (strcmp(argv[i], "--udc-file") == 0 && i + 1 < argc) {
            opts->udc_file = argv[++i];
        } else if (strcmp(argv[i], "--udc") == 0 && i + 1 < argc) {
            opts->udc_name = argv[++i];
        } else if (strcmp(argv[i], "--tcp-port") == 0 && i + 1 < argc) {
            opts->tcp_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            opts->width = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            opts->height = (uint16_t)atoi(argv[++i]);
        } else {
            print_usage(argv[0]);
            return -1;
        }
    }
    return 0;
}

static void run_ep0_event_loop(int ep0_fd, daemon_backend_t *backend)
{
    while (g_running) {
        struct usb_functionfs_event ev;
        ssize_t n = read(ep0_fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            /*
             * EIDRM means "the control request you were about to answer was
             * cancelled" — the host reset or unplugged the cable mid-transfer.
             * Keep serving instead of exiting so the tablet stays on the bus.
             */
            if (errno == EIDRM) {
                fprintf(stderr, "[dl165d] EP0 control request cancelled by host; continuing\n");
                continue;
            }
            fprintf(stderr, "[dl165d] EP0 read error: %s\n", strerror(errno));
            break;
        }
        if (n != (ssize_t)sizeof(ev)) {
            continue;
        }

        switch (ev.type) {
        case FUNCTIONFS_BIND:
            fprintf(stderr, "[dl165d] USB event: BIND\n");
            break;

        case FUNCTIONFS_UNBIND:
        case FUNCTIONFS_DISABLE:
        case FUNCTIONFS_SUSPEND: {
            const char *ev_name = (ev.type == FUNCTIONFS_UNBIND) ? "UNBIND" :
                                  (ev.type == FUNCTIONFS_DISABLE) ? "DISABLE" : "SUSPEND";
            fprintf(stderr, "[dl165d] USB event: %s — clearing screen\n", ev_name);
            backend->ops->on_disconnect(backend);
            break;
        }

        case FUNCTIONFS_ENABLE:
            fprintf(stderr, "[dl165d] USB event: ENABLE (host configured interface!)\n");
            if (backend->ops->on_enable) {
                backend->ops->on_enable(backend);
            }
            break;

        case FUNCTIONFS_RESUME:
            fprintf(stderr, "[dl165d] USB event: RESUME\n");
            break;

        case FUNCTIONFS_SETUP:
            backend->ops->on_setup(backend, &ev.u.setup);
            break;

        default:
            break;
        }
    }
}

int main(int argc, char **argv)
{
    daemon_opts_t opts;
    if (parse_args(argc, argv, &opts) != 0) {
        return 1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    dl165_shm_t *shm = daemon_shm_create(opts.width, opts.height);
    if (!shm) {
        return 1;
    }

    dl165_fb_t fb;
    dl165_fb_init(&fb, (uint16_t *)shm->pixels, DL165_MAX_FB_BYTES / 2U, opts.width, opts.height);

    if (opts.demo_mode) {
        int rc = run_demo_mode(shm, &fb);
        daemon_shm_destroy(shm);
        return rc;
    }

    /* 1. Open FunctionFS ep0/ep1 and register descriptors + interface strings. */
    int ep0_fd = -1;
    int ep1_fd = -1;
    char ep1_path[256];
    if (ffs_open_and_register(opts.ffs_dir, opts.is_gud_mode,
                              &ep0_fd, &ep1_fd, ep1_path, sizeof(ep1_path)) != 0) {
        daemon_shm_destroy(shm);
        return 1;
    }

    /* 2. Optional TCP stream bridge (for Android Emulator & tablet receiver app). */
    tcp_bridge_t bridge;
    if (tcp_bridge_init(&bridge, opts.tcp_port, opts.is_gud_mode, &g_running) != 0) {
        close(ep1_fd);
        close(ep0_fd);
        daemon_shm_destroy(shm);
        return 1;
    }

    /* 3. Create protocol backend and start EP1 reader thread before binding UDC. */
    daemon_env_t env = {
        .ep0_fd   = ep0_fd,
        .ep1_fd   = ep1_fd,
        .ep1_path = ep1_path,
        .fb       = &fb,
        .shm      = shm,
        .bridge   = &bridge,
        .width    = opts.width,
        .height   = opts.height,
        .verbose  = opts.verbose,
        .running  = &g_running,
    };
    daemon_backend_t *backend = opts.is_gud_mode
        ? daemon_backend_gud_create(&env)
        : daemon_backend_dl165_create(&env);
    if (!backend) {
        fprintf(stderr, "[dl165d] Out of memory creating protocol backend\n");
        tcp_bridge_close(&bridge);
        close(ep1_fd);
        close(ep0_fd);
        daemon_shm_destroy(shm);
        return 1;
    }

    if (backend->ops->start(backend) != 0) {
        backend->ops->stop_and_destroy(backend);
        tcp_bridge_close(&bridge);
        close(ep0_fd);
        daemon_shm_destroy(shm);
        return 1;
    }

    /* 4. Bind the USB gadget to the UDC (e.g. `dummy_udc.0`) so the host sees us. */
    if (opts.udc_file && opts.udc_name) {
        fprintf(stderr, "[dl165d] Binding USB gadget to UDC '%s'...\n", opts.udc_name);
        if (ffs_write_sysfs(opts.udc_file, opts.udc_name) != 0) {
            g_running = 0;
        }
    }

    /* 5. Main EP0 event loop: process USB lifecycle & control requests. */
    run_ep0_event_loop(ep0_fd, backend);

    /* 6. Clean shutdown: wake waiters, unbind UDC, stop EP1 thread, release FDs. */
    g_running = 0;
    backend->ops->notify_shutdown(backend);
    ffs_unbind_udc(opts.udc_file, opts.udc_name);
    backend->ops->stop_and_destroy(backend);
    tcp_bridge_close(&bridge);
    close(ep0_fd);
    daemon_shm_destroy(shm);
    return 0;
}
