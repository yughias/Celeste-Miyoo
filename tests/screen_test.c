/* Checks the presenting thread against a simulated framebuffer: every frame must reach the screen whole, in order and
 * unchanged, also across a back buffer reset. Linked with --wrap so no real display is touched. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { W = 640, H = 480, PAGES = 3, FRAMES = 300 };
static uint32_t *fb;
static int fb_fd = -1, shown, lit;
static uint32_t colour(int i) { return 0xff000000u | (uint32_t)(i * 7 % 251) | (uint32_t)(i * 13 % 241) << 8 | (uint32_t)(i * 29 % 239) << 16; }

int __real_open(const char *p, int f, ...);
int __real_ioctl(int fd, unsigned long r, ...);
int __wrap_open(const char *p, int f, ...) {
    if (strcmp(p, "/dev/fb0")) return __real_open(p, f, 0);
    fb_fd = memfd_create("fb", 0);
    if (ftruncate(fb_fd, W * H * PAGES * 4)) abort();
    fb = mmap(NULL, W * H * PAGES * 4, PROT_READ, MAP_SHARED, fb_fd, 0);
    return fb_fd;
}
int __wrap_ioctl(int fd, unsigned long r, void *arg) {
    if (fd != fb_fd) return __real_ioctl(fd, r, arg);
    struct fb_var_screeninfo *v = arg;
    if (r == FBIOGET_VSCREENINFO) { memset(v, 0, sizeof *v); v->xres = v->xres_virtual = W; v->yres = H; v->yres_virtual = H * PAGES; v->bits_per_pixel = 32; return 0; }
    if (r == FBIOGET_FSCREENINFO) { struct fb_fix_screeninfo *x = arg; memset(x, 0, sizeof *x); x->line_length = W * 4; return 0; }
    if (r != FBIOPAN_DISPLAY) return -1;
    uint32_t c = colour(shown), want = 0xff000000u | (c & 0xff00) | (c >> 16 & 255) | (c & 255) << 16; /* the panel wants blue first */
    const uint32_t *page = fb + (size_t)v->yoffset * W;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t w = y >= 60 && y < 420 ? want : 0;
            int counter = getenv("FNA3D_FPS") == NULL && y >= H - 23 && y < H - 8 && x >= W - 92 && x < W - 8; /* upside down */
            if (counter) { lit += page[y * W + x] == 0xffffffffu; continue; }
            if (page[y * W + x] != w) { printf("frame %d, pixel %d,%d: %08x expected %08x\n", shown, x, y, page[y * W + x], w); _exit(1); }
        }
    if (shown == FRAMES - 1 && getenv("SHOT")) { /* as seen on the device */
        FILE *f = fopen(getenv("SHOT"), "wb");
        fprintf(f, "P6 %d %d 255\n", W, H);
        for (int i = W * H - 1; i >= 0; i--) { uint8_t p[3] = {page[i] >> 16, page[i] >> 8, page[i]}; fwrite(p, 1, 3, f); }
        fclose(f);
    }
    shown++;
    usleep(shown % 3 * 1500);
    return 0;
}

typedef void *P;
P FNA3D_CreateDevice(P params, uint8_t debug);
void FNA3D_ResetBackbuffer(P d, P params);
void FNA3D_DestroyDevice(P d);
void FNA3D_Clear(P d, int options, float *c, float depth, int stencil);
void FNA3D_SwapBuffers(P d, P a, P b, P w);
int __wrap_open(const char *path, int flags, ...);
int __wrap_open64(const char *path, int flags) { return __wrap_open(path, flags); }

int main(void) {
    int32_t params[32] = {W, 360};
    P dev = FNA3D_CreateDevice(params, 0);
    for (int i = 0; i < FRAMES; i++) {
        float c[4];
        for (int k = 0; k < 4; k++) c[k] = (colour(i) >> k * 8 & 255) / 255.f;
        if (i % 50 == 49) FNA3D_ResetBackbuffer(dev, params);
        FNA3D_Clear(dev, 1, c, 1, 0);
        if (i % 4 == 0) usleep(2000);
        FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
    }
    FNA3D_DestroyDevice(dev);
    if (shown != FRAMES) { printf("%d of %d frames shown\n", shown, FRAMES); return 1; }
    if (!lit != (getenv("FNA3D_FPS") != NULL)) { printf("frame counter: %d dots\n", lit); return 1; }
    puts("screen checks passed");
    return 0;
}
