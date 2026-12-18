/*
 * host-preview/main.c — Lightweight SDL2 live viewer for `/dl165_fb`.
 *
 * Maps the POSIX shared-memory framebuffer written by `dl165d` and displays it
 * in a resizable window on your Fedora desktop. Lets you verify in Phase 1 that
 * Linux's real `udl.ko` driver is rendering your extended GNOME desktop cleanly!
 */

#define _POSIX_C_SOURCE 200809L

#include <SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "framebuffer.h"

int main(void)
{
    int fd = shm_open(DL165_SHM_NAME, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(stderr, "[dl165-preview] Cannot open %s: %s\n", DL165_SHM_NAME, strerror(errno));
        fprintf(stderr, "[dl165-preview] Start `dl165d` first (e.g. `./dl165d --demo`).\n");
        return 1;
    }

    void *mem = mmap(NULL, sizeof(dl165_shm_t), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mem == MAP_FAILED) {
        perror("[dl165-preview] mmap");
        return 1;
    }
    const dl165_shm_t *shm = (const dl165_shm_t *)mem;
    if (shm->magic != DL165_SHM_MAGIC) {
        fprintf(stderr, "[dl165-preview] Unexpected shared memory magic 0x%08x\n", shm->magic);
        munmap(mem, sizeof(dl165_shm_t));
        return 1;
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "[dl165-preview] SDL_Init failed: %s\n", SDL_GetError());
        munmap(mem, sizeof(dl165_shm_t));
        return 1;
    }

    uint32_t cur_w = shm->width ? shm->width : 1280U;
    uint32_t cur_h = shm->height ? shm->height : 800U;

    SDL_Window *win = SDL_CreateWindow("FireHD10 DL-165 Virtual Monitor",
                                       SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       (int)cur_w, (int)cur_h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }

    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565,
                                         SDL_TEXTUREACCESS_STREAMING,
                                         (int)cur_w, (int)cur_h);

    uint64_t last_seq = 0;
    uint32_t frames_this_sec = 0;
    uint32_t last_fps_tick = SDL_GetTicks();
    bool running = true;

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT ||
                (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE)) {
                running = false;
            }
        }

        uint32_t w = shm->width;
        uint32_t h = shm->height;
        if (w >= 320 && w <= DL165_MAX_WIDTH && h >= 240 && h <= DL165_MAX_HEIGHT &&
            (w != cur_w || h != cur_h)) {
            cur_w = w;
            cur_h = h;
            SDL_DestroyTexture(tex);
            tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB565,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    (int)cur_w, (int)cur_h);
            SDL_SetWindowSize(win, (int)cur_w, (int)cur_h);
        }

        uint64_t seq = shm->frame_seq;
        if (seq != last_seq) {
            last_seq = seq;
            frames_this_sec++;

            if (shm->blanked) {
                SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
                SDL_RenderClear(ren);
            } else {
                SDL_UpdateTexture(tex, NULL, shm->pixels, (int)(cur_w * 2U));
                SDL_RenderClear(ren);
                SDL_RenderCopy(ren, tex, NULL, NULL);
            }
            SDL_RenderPresent(ren);
        } else {
            SDL_Delay(5);
        }

        uint32_t now = SDL_GetTicks();
        if (now - last_fps_tick >= 1000U) {
            char title[128];
            snprintf(title, sizeof(title), "FireHD10 DL-165 Preview — %ux%u (%u updates/s)%s",
                     cur_w, cur_h, frames_this_sec, shm->blanked ? " [BLANKED]" : "");
            SDL_SetWindowTitle(win, title);
            frames_this_sec = 0;
            last_fps_tick = now;
        }
    }

    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    munmap(mem, sizeof(dl165_shm_t));
    return 0;
}
