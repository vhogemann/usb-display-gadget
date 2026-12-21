/*
 * surface_renderer.h — Android `ANativeWindow` RGB565 presenter & contrast LUT.
 *
 * Isolates all `ANativeWindow` geometry configuration, dirty-rectangle locking,
 * blanking, and 65,536-entry RGB565 contrast scaling from the TCP/protocol code.
 */

#ifndef ANDROID_SURFACE_RENDERER_H
#define ANDROID_SURFACE_RENDERER_H

#include <android/native_window.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "framebuffer.h"

typedef struct {
    pthread_mutex_t lock;
    ANativeWindow  *window;
    uint32_t        cur_win_w;
    uint32_t        cur_win_h;

    /* Display contrast adjustment (50..200%, 100% = zero-overhead memcpy bypass). */
    int             contrast_percent;
    uint16_t        contrast_lut[65536];
    bool            redraw_requested;
} surface_renderer_t;

/* Initialize renderer defaults (100% contrast, no window attached). */
void surface_renderer_init(surface_renderer_t *r);

/* Replace the active `ANativeWindow` (releases any prior window; NULL detaches). */
void surface_renderer_set_window(surface_renderer_t *r, ANativeWindow *win);

/* Update contrast (clamped to 50..200%) and schedule an immediate full redraw. */
void surface_renderer_set_contrast(surface_renderer_t *r, int percent);

/* Request an immediate full-surface redraw (e.g. after screen rotation). */
void surface_renderer_request_redraw(surface_renderer_t *r);

/* Atomically read and clear the pending redraw request flag. */
bool surface_renderer_consume_redraw(surface_renderer_t *r);

/* Blit `fb` onto the Android Surface (using dirty-rect lock unless `force_full`). */
void surface_renderer_present(surface_renderer_t *r, const dl165_fb_t *fb, bool force_full);

/* Clear `fb` pixels to black, mark blanked, present immediately, and reset dirty rect. */
void surface_renderer_clear_and_blank(surface_renderer_t *r, dl165_fb_t *fb);

#endif /* ANDROID_SURFACE_RENDERER_H */
