/*
 * shm_fb.h — Shared-memory (desktop Linux) / heap (Android) framebuffer store.
 *
 * Encapsulates creation, teardown, atomic publishing, and screen blanking for
 * `dl165_shm_t` so the rest of `dl165d` stays free of POSIX SHM boilerplate.
 */

#ifndef DAEMON_SHM_FB_H
#define DAEMON_SHM_FB_H

#include <stdint.h>

#include "framebuffer.h"

/* Allocate and initialize the framebuffer backing store (POSIX SHM or heap). */
dl165_shm_t *daemon_shm_create(uint32_t width, uint32_t height);

/* Unmap/unlink (desktop) or free (Android) the framebuffer backing store. */
void daemon_shm_destroy(dl165_shm_t *shm);

/* Publish updated framebuffer dimensions, blank state, dirty rect, and seq. */
void daemon_shm_publish(dl165_shm_t *shm, dl165_fb_t *fb);

/* Zero visible pixels, set blanked=true, mark full screen dirty, and publish. */
void daemon_shm_clear_and_blank(dl165_shm_t *shm, dl165_fb_t *fb);

#endif /* DAEMON_SHM_FB_H */
