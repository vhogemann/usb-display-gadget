/*
 * jni_bridge.c — Thin Android JNI entrypoint & TCP stream session manager.
 *
 * Delegates rendering and protocol handling to focused modules:
 *   - `surface_renderer.{h,c}` — `ANativeWindow` RGB565 blitter + contrast LUT
 *   - `stream_common.{h,c}`    — TCP connect, monotonic clock, poll-read helpers
 *   - `stream_gud.{h,c}`       — Framed `"GUD1"` LZ4/raw dirty-rect receiver
 *   - `stream_dl165.{h,c}`     — Raw `0xAF` DisplayLink receiver with coalescing
 */

#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include "dl165_proto.h"
#include "framebuffer.h"
#include "stream_common.h"
#include "stream_dl165.h"
#include "stream_gud.h"
#include "surface_renderer.h"

#define LOG_TAG "DL165Android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

typedef struct {
    pthread_mutex_t    status_lock;
    pthread_t          thread;
    volatile bool      running;
    bool               thread_started;
    bool               renderer_inited;

    surface_renderer_t renderer;
    char               host[64];
    int                port;

    /* Live status string shown in MainActivity's top-left HUD pill. */
    char               status_text[160];
} receiver_state_t;

static receiver_state_t g_state = {
    .status_lock     = PTHREAD_MUTEX_INITIALIZER,
    .running         = false,
    .thread_started  = false,
    .renderer_inited = false,
    .status_text     = "Idle",
};

static void ensure_renderer_inited(void)
{
    if (!g_state.renderer_inited) {
        surface_renderer_init(&g_state.renderer);
        g_state.renderer_inited = true;
    }
}

static void set_status_cb(void *ctx, const char *msg)
{
    receiver_state_t *st = (receiver_state_t *)ctx;
    pthread_mutex_lock(&st->status_lock);
    snprintf(st->status_text, sizeof(st->status_text), "%s", msg);
    pthread_mutex_unlock(&st->status_lock);
}

static void *receiver_thread_main(void *arg)
{
    (void)arg;
    (void)setpriority(PRIO_PROCESS, 0, -4); /* THREAD_PRIORITY_DISPLAY */
    LOGI("Receiver thread started (%s:%d)", g_state.host, g_state.port);

    const size_t pixel_cap = (size_t)DL165_MAX_WIDTH * (size_t)DL165_MAX_HEIGHT;
    uint16_t *pixel_mem = calloc(pixel_cap, sizeof(uint16_t));
    const size_t rx_cap = 64U * 1024U;
    uint8_t *rx_buf = malloc(rx_cap);

    if (!pixel_mem || !rx_buf) {
        LOGE("Failed to allocate framebuffer/rx memory");
        free(pixel_mem);
        free(rx_buf);
        set_status_cb(&g_state, "Error: out of memory");
        return NULL;
    }

    dl165_fb_t fb;
    dl165_fb_init(&fb, pixel_mem, pixel_cap, 1280, 800);

    dl165_proto_t proto;
    dl165_proto_init(&proto, &fb, 1280, 800, 60);

    const stream_host_t host = {
        .renderer   = &g_state.renderer,
        .running    = &g_state.running,
        .set_status = set_status_cb,
        .ctx        = &g_state,
    };

    while (g_state.running) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Waiting for DL-165 stream on %s:%d...",
                 g_state.host, g_state.port);
        set_status_cb(&g_state, msg);

        int sock = stream_connect_tcp(g_state.host, g_state.port);
        if (sock < 0) {
            struct timespec ts = {0, 500 * 1000 * 1000}; /* retry every 500 ms */
            nanosleep(&ts, NULL);
            continue;
        }

        LOGI("Connected to stream at %s:%d!", g_state.host, g_state.port);
        set_status_cb(&g_state, "Connected — waiting for first frame...");

        /* Auto-detect framed GUD1 vs raw DisplayLink 0xAF stream from first 4 bytes. */
        uint8_t probe[4];
        if (stream_recv_exact_poll(sock, probe, 4U, &fb, &host) != 0) {
            close(sock);
            continue;
        }

        if (probe[0] == 'G' && probe[1] == 'U' && probe[2] == 'D' && probe[3] == '1') {
            stream_run_gud_session(sock, probe, &fb, &host);
        } else {
            stream_run_dl165_session(sock, probe, &proto, &fb, rx_buf, rx_cap, &host);
        }

        close(sock);

        /* Clear the display to black when the stream closes (e.g. daemon stopped / USB ADB). */
        surface_renderer_clear_and_blank(&g_state.renderer, &fb);

        /* Pause briefly before reconnecting so we don't spin while host is idle. */
        if (g_state.running) {
            struct timespec ts = {0, 500 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }

    dl165_proto_destroy(&proto);
    free(rx_buf);
    free(pixel_mem);
    LOGI("Receiver thread stopped.");
    return NULL;
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeStart(JNIEnv *env, jobject thiz,
                                                 jobject surface, jstring host_j, jint port)
{
    (void)thiz;
    ensure_renderer_inited();

    /* Stop any previous session cleanly before starting a new one. */
    if (g_state.thread_started) {
        g_state.running = false;
        pthread_join(g_state.thread, NULL);
        g_state.thread_started = false;
    }

    ANativeWindow *win = ANativeWindow_fromSurface(env, surface);
    surface_renderer_set_window(&g_state.renderer, win);
    if (!win) {
        LOGE("ANativeWindow_fromSurface returned NULL");
        return;
    }

    const char *host_utf = (*env)->GetStringUTFChars(env, host_j, NULL);
    snprintf(g_state.host, sizeof(g_state.host), "%s", host_utf ? host_utf : "127.0.0.1");
    if (host_utf) {
        (*env)->ReleaseStringUTFChars(env, host_j, host_utf);
    }
    g_state.port = (int)port;

    g_state.running = true;
    if (pthread_create(&g_state.thread, NULL, receiver_thread_main, NULL) == 0) {
        g_state.thread_started = true;
    } else {
        LOGE("pthread_create failed");
        g_state.running = false;
    }
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeStop(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;

    if (g_state.thread_started) {
        g_state.running = false;
        pthread_join(g_state.thread, NULL);
        g_state.thread_started = false;
    }
    if (g_state.renderer_inited) {
        surface_renderer_set_window(&g_state.renderer, NULL);
    }
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeSetContrast(JNIEnv *env, jobject thiz, jint percent)
{
    (void)env;
    (void)thiz;
    ensure_renderer_inited();
    surface_renderer_set_contrast(&g_state.renderer, (int)percent);
}

JNIEXPORT void JNICALL
Java_com_firehd10_dl165_MainActivity_nativeRequestRedraw(JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    ensure_renderer_inited();
    surface_renderer_request_redraw(&g_state.renderer);
}

JNIEXPORT jstring JNICALL
Java_com_firehd10_dl165_MainActivity_nativeGetStatus(JNIEnv *env, jobject thiz)
{
    (void)thiz;
    char copy[160];
    pthread_mutex_lock(&g_state.status_lock);
    snprintf(copy, sizeof(copy), "%s", g_state.status_text);
    pthread_mutex_unlock(&g_state.status_lock);
    return (*env)->NewStringUTF(env, copy);
}
