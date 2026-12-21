/*
 * stream_gud.h — Framed `"GUD1"` TCP receiver session for Android NDK.
 */

#ifndef ANDROID_STREAM_GUD_H
#define ANDROID_STREAM_GUD_H

#include <stdint.h>

#include "framebuffer.h"
#include "stream_common.h"

/*
 * Run a framed GUD1 session on `sock`, starting with the 4 already-probed
 * magic bytes `probe[0..3] == "GUD1"`. Returns when the stream closes or
 * `*host->running` becomes false.
 */
void stream_run_gud_session(int sock, const uint8_t probe[4],
                            dl165_fb_t *fb, const stream_host_t *host);

#endif /* ANDROID_STREAM_GUD_H */
