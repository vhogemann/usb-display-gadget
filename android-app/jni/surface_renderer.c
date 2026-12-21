/*
 * surface_renderer.c — Android `ANativeWindow` RGB565 presenter & contrast LUT.
 *
 * Presents the decoded RGB565 framebuffer directly onto Android's SurfaceView
 * via `ANativeWindow_lock()` + row memcpy (or 64K LUT remap) + `unlockAndPost()`.
 * SurfaceFlinger hardware-scales the RGB565 buffer (e.g. 1280x800) to fill the
 * panel automatically with zero GLES shader overhead.
 */

#include "surface_renderer.h"

#include <android/log.h>
#include <stddef.h>
#include <string.h>

#define LOG_TAG "DL165Android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/*
 * Precompute a 65,536-entry RGB565 lookup table for contrast scaling.
 * Must be called with `r->lock` held.
 */
static void rebuild_contrast_lut(surface_renderer_t *r, int percent)
{
    if (percent < 50) percent = 50;
    if (percent > 200) percent = 200;
    if (percent == 100) {
        return; /* Fast memcpy path bypasses the LUT completely. */
    }

    const float scale = (float)percent / 100.0f;
    for (uint32_t px = 0U; px < 65536U; px++) {
        uint32_t rv = (px >> 11) & 0x1FU;
        uint32_t gv = (px >> 5)  & 0x3FU;
        uint32_t bv =  px        & 0x1FU;

        float fr = ((float)rv - 15.5f) * scale + 15.5f;
        float fg = ((float)gv - 31.5f) * scale + 31.5f;
        float fb = ((float)bv - 15.5f) * scale + 15.5f;

        uint32_t nr = (fr < 0.0f) ? 0U : (fr >= 31.0f ? 31U : (uint32_t)(fr + 0.5f));
        uint32_t ng = (fg < 0.0f) ? 0U : (fg >= 63.0f ? 63U : (uint32_t)(fg + 0.5f));
        uint32_t nb = (fb < 0.0f) ? 0U : (fb >= 31.0f ? 31U : (uint32_t)(fb + 0.5f));

        r->contrast_lut[px] = (uint16_t)((nr << 11) | (ng << 5) | nb);
    }
}

void surface_renderer_init(surface_renderer_t *r)
{
    pthread_mutex_init(&r->lock, NULL);
    r->window = NULL;
    r->cur_win_w = 0U;
    r->cur_win_h = 0U;
    r->contrast_percent = 100;
    r->redraw_requested = false;
}

void surface_renderer_set_window(surface_renderer_t *r, ANativeWindow *win)
{
    pthread_mutex_lock(&r->lock);
    ANativeWindow *old = r->window;
    r->window = win;
    r->cur_win_w = 0U;
    r->cur_win_h = 0U;
    pthread_mutex_unlock(&r->lock);

    if (old) {
        ANativeWindow_release(old);
    }
}

void surface_renderer_set_contrast(surface_renderer_t *r, int percent)
{
    int clamped = percent;
    if (clamped < 50) clamped = 50;
    if (clamped > 200) clamped = 200;

    pthread_mutex_lock(&r->lock);
    if (clamped != r->contrast_percent) {
        rebuild_contrast_lut(r, clamped);
        r->contrast_percent = clamped;
    }
    r->redraw_requested = true;
    pthread_mutex_unlock(&r->lock);
}

void surface_renderer_request_redraw(surface_renderer_t *r)
{
    pthread_mutex_lock(&r->lock);
    r->redraw_requested = true;
    pthread_mutex_unlock(&r->lock);
}

bool surface_renderer_consume_redraw(surface_renderer_t *r)
{
    pthread_mutex_lock(&r->lock);
    bool need = r->redraw_requested;
    r->redraw_requested = false;
    pthread_mutex_unlock(&r->lock);
    return need;
}

/*
 * Blit our decoded RGB565 framebuffer into the Android Surface.
 *
 * `ANativeWindow_Buffer.stride` may be wider than `fb->width` for GPU row
 * alignment, so we copy row-by-row (`height` rows of `width * 2` bytes).
 */
void surface_renderer_present(surface_renderer_t *r, const dl165_fb_t *fb, bool force_full)
{
    ANativeWindow *win = r->window;
    if (!win || !fb || fb->width == 0U || fb->height == 0U) {
        return;
    }

    bool geom_changed = false;
    if (fb->width != r->cur_win_w || fb->height != r->cur_win_h) {
        /* Tell Android our buffer resolution & RGB565 pixel format. */
        int rc = ANativeWindow_setBuffersGeometry(win,
                                                  (int32_t)fb->width,
                                                  (int32_t)fb->height,
                                                  WINDOW_FORMAT_RGB_565);
        if (rc != 0) {
            LOGE("ANativeWindow_setBuffersGeometry(%ux%u) failed: %d",
                 fb->width, fb->height, rc);
            return;
        }
        r->cur_win_w = fb->width;
        r->cur_win_h = fb->height;
        geom_changed = true;
        LOGI("Configured ANativeWindow geometry: %ux%u RGB565", fb->width, fb->height);
    }

    bool use_dirty = !geom_changed && !force_full && !fb->blanked &&
                     fb->has_dirty && fb->dirty_x2 > fb->dirty_x1 && fb->dirty_y2 > fb->dirty_y1;
    ARect dirty;
    if (use_dirty) {
        dirty.left   = (int32_t)fb->dirty_x1;
        dirty.top    = (int32_t)fb->dirty_y1;
        dirty.right  = (int32_t)fb->dirty_x2;
        dirty.bottom = (int32_t)fb->dirty_y2;
    }

    ANativeWindow_Buffer out;
    if (ANativeWindow_lock(win, &out, use_dirty ? &dirty : NULL) != 0) {
        return;
    }

    uint16_t *dst = (uint16_t *)out.bits;
    const uint32_t copy_w = (fb->width  < (uint32_t)out.width)  ? fb->width  : (uint32_t)out.width;
    const uint32_t copy_h = (fb->height < (uint32_t)out.height) ? fb->height : (uint32_t)out.height;

    uint32_t x0 = 0U, y0 = 0U, x1 = copy_w, y1 = copy_h;
    if (use_dirty) {
        /* SurfaceFlinger may expand `dirty` (e.g. buffer age); obey its returned box. */
        if (dirty.left > 0) x0 = (uint32_t)dirty.left;
        if (dirty.top  > 0) y0 = (uint32_t)dirty.top;
        if (dirty.right > 0 && (uint32_t)dirty.right < x1) x1 = (uint32_t)dirty.right;
        if (dirty.bottom > 0 && (uint32_t)dirty.bottom < y1) y1 = (uint32_t)dirty.bottom;
        if (x0 >= x1 || y0 >= y1) {
            x0 = 0U; y0 = 0U; x1 = copy_w; y1 = copy_h;
        }
    }
    const uint32_t rect_w = x1 - x0;

    if (fb->blanked) {
        for (uint32_t y = 0U; y < copy_h; y++) {
            memset(&dst[(size_t)y * (size_t)out.stride], 0, (size_t)copy_w * sizeof(uint16_t));
        }
    } else {
        pthread_mutex_lock(&r->lock);
        const int contrast = r->contrast_percent;
        if (contrast == 100) {
            pthread_mutex_unlock(&r->lock);
            for (uint32_t y = y0; y < y1; y++) {
                memcpy(&dst[(size_t)y * (size_t)out.stride + x0],
                       &fb->pixels[(size_t)y * (size_t)fb->width + x0],
                       (size_t)rect_w * sizeof(uint16_t));
            }
        } else {
            /* Keep r->lock held so contrast_lut cannot tear mid-frame. */
            const uint16_t *lut = r->contrast_lut;
            for (uint32_t y = y0; y < y1; y++) {
                uint16_t *dst_row = &dst[(size_t)y * (size_t)out.stride + x0];
                const uint16_t *src_row = &fb->pixels[(size_t)y * (size_t)fb->width + x0];
                for (uint32_t x = 0U; x < rect_w; x++) {
                    dst_row[x] = lut[src_row[x]];
                }
            }
            pthread_mutex_unlock(&r->lock);
        }
    }

    ANativeWindow_unlockAndPost(win);
}

void surface_renderer_clear_and_blank(surface_renderer_t *r, dl165_fb_t *fb)
{
    if (fb->pixels && fb->width > 0U && fb->height > 0U) {
        memset(fb->pixels, 0, (size_t)fb->width * (size_t)fb->height * sizeof(uint16_t));
    }
    fb->blanked = true;
    surface_renderer_present(r, fb, true);
    dl165_fb_reset_dirty(fb);
}
