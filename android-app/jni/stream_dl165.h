/*
 * stream_dl165.h — Raw `0xAF` DisplayLink DL-165 TCP receiver session.
 */

#ifndef ANDROID_STREAM_DL165_H
#define ANDROID_STREAM_DL165_H

#include <stddef.h>
#include <stdint.h>

#include "dl165_proto.h"
#include "framebuffer.h"
#include "stream_common.h"

/*
 * Run a raw DisplayLink `0xAF` session on `sock`, feeding the 4 already-probed
 * bytes first, and using `rx_buf[0..rx_cap)` for chunked socket reads.
 */
void stream_run_dl165_session(int sock, const uint8_t probe[4],
                              dl165_proto_t *proto, dl165_fb_t *fb,
                              uint8_t *rx_buf, size_t rx_cap,
                              const stream_host_t *host);

#endif /* ANDROID_STREAM_DL165_H */
