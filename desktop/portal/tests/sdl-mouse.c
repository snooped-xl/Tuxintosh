// SPDX-License-Identifier: GPL-3.0-or-later
// Keyboard and microphone remain unused. Parent supplies commands via a pipe.
#include <SDL.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>

static int error(const char *op) {
    fprintf(stderr, "%s: %s\n", op, SDL_GetError());
    return 1;
}

int main(void) {
    struct stat st;
    const char *rt = getenv("XDG_RUNTIME_DIR"), *driver = getenv("SDL_VIDEODRIVER");
    if (!rt || strncmp(rt, "/tmp/tux-sdl-", 13) || lstat(rt, &st) ||
        !S_ISDIR(st.st_mode) || st.st_uid!=getuid() || (st.st_mode & 077) ||
        !driver || !getenv("WAYLAND_DISPLAY") || strcmp(getenv("WAYLAND_DISPLAY"), "tuxintosh-0") ||
        (!strcmp(driver,"x11") && (!getenv("DISPLAY") || atoi(getenv("DISPLAY")+1) < 10000)))
        return 77;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (SDL_Init(SDL_INIT_VIDEO) < 0) return error("video");
    if (strcmp(SDL_GetCurrentVideoDriver(), driver)) return 77;
    printf("driver %s\n", driver);
    SDL_Window *w = SDL_CreateWindow("SDL capture fixture", SDL_WINDOWPOS_UNDEFINED,
        SDL_WINDOWPOS_UNDEFINED, 360, 240, SDL_WINDOW_SHOWN);
    if (!w) return error("window");
    SDL_Surface *screen = SDL_GetWindowSurface(w);
    if (!screen) return error("surface");
    SDL_FillRect(screen, NULL, SDL_MapRGB(screen->format, 7, 55, 102));
    if (SDL_UpdateWindowSurface(w) < 0) return error("update");
    puts("ready");
    struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
    for (;;) {
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 8)) {
            switch (e.type) {
            case SDL_QUIT: goto done;
            case SDL_WINDOWEVENT:
                if (e.window.event==SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event==SDL_WINDOWEVENT_FOCUS_LOST)
                    printf("focus %d\n", e.window.event==SDL_WINDOWEVENT_FOCUS_GAINED);
                if (e.window.event==SDL_WINDOWEVENT_ENTER || e.window.event==SDL_WINDOWEVENT_LEAVE)
                    printf("pointer %d\n", e.window.event==SDL_WINDOWEVENT_ENTER);
                break;
            case SDL_MOUSEMOTION:
                printf("motion %d %d %d %d %d\n", SDL_GetRelativeMouseMode(), e.motion.xrel, e.motion.yrel, e.motion.x, e.motion.y);
                break;
            case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP:
                printf("button %d %d %d\n", SDL_GetRelativeMouseMode(), e.button.button, e.type==SDL_MOUSEBUTTONDOWN);
                break;
            case SDL_MOUSEWHEEL:
                printf("wheel %d %d %d %.4f %.4f\n", SDL_GetRelativeMouseMode(), e.wheel.x, e.wheel.y, e.wheel.preciseX, e.wheel.preciseY);
                break;
            }
        }
        if (poll(&pfd,1,0)>0) {
            char c;
            if (read(STDIN_FILENO,&c,1)!=1 || c=='q') break;
            if (c=='s' || c=='h') {
                if (SDL_ShowCursor(c=='s'?SDL_ENABLE:SDL_DISABLE)<0) return error("show");
                printf("show %d\n",SDL_ShowCursor(SDL_QUERY));
            }
            if (c=='g' || c=='u') {
                SDL_SetWindowMouseGrab(w,c=='g'?SDL_TRUE:SDL_FALSE);
                printf("grab %d\n",SDL_GetWindowMouseGrab(w));
            }
            if (c=='1' || c=='0') {
                if (SDL_SetRelativeMouseMode(c=='1'?SDL_TRUE:SDL_FALSE) < 0) return error("relative");
                printf("mode %d\n",SDL_GetRelativeMouseMode());
            }
        }
    }
done:
    SDL_DestroyWindow(w);
    SDL_Quit();
    return 0;
}
