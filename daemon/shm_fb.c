/*
 * shm_fb.c — Shared-memory (desktop Linux) / heap (Android) framebuffer store.
 *
 *   - On desktop Linux: POSIX shared memory (`/dl165_fb`) so `dl165-preview`
 *     can map it read-only with zero copies.
 *   - On Android (`bionic` has no `shm_open`): plain heap allocation (frames
 *     reach our Android receiver app over `--tcp-port 5565` on localhost).
 */

#define _POSIX_C_SOURCE 200809L

#include "shm_fb.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

dl165_shm_t *daemon_shm_create(uint32_t width, uint32_t height)
{
#ifdef __ANDROID__
    dl165_shm_t *shm = calloc(1, sizeof(dl165_shm_t));
    if (!shm) {
        perror("[dl165d] calloc");
        return NULL;
    }
#else
    shm_unlink(DL165_SHM_NAME);
    int fd = shm_open(DL165_SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) {
        perror("[dl165d] shm_open");
        return NULL;
    }
    /* Ensure non-root preview viewer can open shared memory if daemon runs as root. */
    (void)fchmod(fd, 0666);

    if (ftruncate(fd, (off_t)sizeof(dl165_shm_t)) < 0) {
        perror("[dl165d] ftruncate");
        close(fd);
        return NULL;
    }

    void *mem = mmap(NULL, sizeof(dl165_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) {
        perror("[dl165d] mmap");
        return NULL;
    }

    dl165_shm_t *shm = (dl165_shm_t *)mem;
    memset(shm, 0, sizeof(*shm));
#endif
    shm->magic = DL165_SHM_MAGIC;
    shm->width = width;
    shm->height = height;
    shm->blanked = 0;
    shm->frame_seq = 1;
    return shm;
}

void daemon_shm_destroy(dl165_shm_t *shm)
{
    if (!shm) {
        return;
    }
#ifdef __ANDROID__
    free(shm);
#else
    munmap(shm, sizeof(*shm));
    shm_unlink(DL165_SHM_NAME);
#endif
}

void daemon_shm_publish(dl165_shm_t *shm, dl165_fb_t *fb)
{
    shm->width   = fb->width;
    shm->height  = fb->height;
    shm->blanked = fb->blanked ? 1U : 0U;
    if (fb->has_dirty) {
        shm->dirty_x1 = fb->dirty_x1;
        shm->dirty_y1 = fb->dirty_y1;
        shm->dirty_x2 = fb->dirty_x2;
        shm->dirty_y2 = fb->dirty_y2;
        dl165_fb_reset_dirty(fb);
    }
    __sync_synchronize();
    shm->frame_seq++;
}

void daemon_shm_clear_and_blank(dl165_shm_t *shm, dl165_fb_t *fb)
{
    if (fb->pixels && fb->width > 0U && fb->height > 0U) {
        memset(fb->pixels, 0, (size_t)fb->width * (size_t)fb->height * sizeof(uint16_t));
    }
    fb->blanked = true;
    fb->has_dirty = true;
    fb->dirty_x1 = 0U;
    fb->dirty_y1 = 0U;
    fb->dirty_x2 = fb->width;
    fb->dirty_y2 = fb->height;
    daemon_shm_publish(shm, fb);
}
