/* Checks drawing while the card is slow: no frame waits long for it, what is left out appears later, and a picture that is
 * drawn only once is always complete. Stand-ins for mincore and madvise play the card.
 * Usage: card_test pattern.ref     (link with -Wl,--wrap=mincore,--wrap=madvise) */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define F(r, n, ...) extern r FNA3D_##n(__VA_ARGS__)
typedef void *P;
F(P, CreateDevice, P, uint8_t); F(void, DestroyDevice, P); F(void, SwapBuffers, P, P, P, P); F(void, Clear, P, int, P, float, int);
F(P, CreateTexture2D, P, int, int, int, int, uint8_t); F(void, SetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, GetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, AddDisposeTexture, P, P); F(void, ReadBackbuffer, P, int, int, int, int, P, int);
F(P, Image_Load, P, P, P, P, int *, int *, int *, int, int, uint8_t); F(void, Image_Free, P);
F(P, GenVertexBuffer, P, uint8_t, int, int); F(P, GenIndexBuffer, P, uint8_t, int, int);
F(void, SetVertexBufferData, P, P, int, P, int, int, int, int); F(void, SetIndexBufferData, P, P, int, P, int, int);
F(void, ApplyVertexBufferBindings, P, P, int, uint8_t, int); F(void, VerifySampler, P, int, P, P); F(void, SetBlendState, P, P);
F(void, SetRenderTargets, P, P, int, P, int, uint8_t); F(void, SetViewport, P, P);
F(void, DrawIndexedPrimitives, P, int, int, int, int, int, int, P, int);
typedef struct { int16_t x, y; uint8_t w, h, dx, dy; } cell;
extern int32_t Miyoo_SetGrid(P, P, const cell *, int32_t);
extern void Miyoo_Note(int32_t, int32_t);
extern unsigned raster_tiles_late;

/* ---- the card ---- */
static pthread_mutex_t card = PTHREAD_MUTEX_INITIALIZER;
static struct { uintptr_t from, to; } delivered[4096];
static int parts, delay_ms, reads;
int __wrap_madvise(void *at, size_t len, int advice) {
    (void)advice;
    pthread_mutex_lock(&card);
    int ms = delay_ms;
    pthread_mutex_unlock(&card);
    usleep(ms * 1000);
    pthread_mutex_lock(&card);
    reads++;
    if (parts < 4096) { delivered[parts].from = (uintptr_t)at; delivered[parts++].to = (uintptr_t)at + len; }
    pthread_mutex_unlock(&card);
    return 0;
}
int __wrap_mincore(void *at, size_t len, unsigned char *here) {
    pthread_mutex_lock(&card);
    for (size_t k = 0; k < (len + 4095) / 4096; k++) {
        here[k] = 0;
        for (int i = 0; i < parts; i++) here[k] |= (uintptr_t)at + k * 4096 >= delivered[i].from && (uintptr_t)at + k * 4096 < delivered[i].to;
    }
    pthread_mutex_unlock(&card);
    return 0;
}
static void card_is(int ms) { pthread_mutex_lock(&card); delay_ms = ms; parts = reads = 0; pthread_mutex_unlock(&card); }

enum { W = 320, H = 180, MOST = 64 };
typedef struct { float x, y, z; uint32_t c; float u, v; } vtx;
static P dev, vb, ib;
static int pw, ph;
static const char *path;
static vtx v[MOST * 4];
static int quads;
static int32_t rd(P f, char *b, int32_t n) { return (int32_t)fread(b, 1, n, f); }
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static P sheet(void) { /* a new one each time, so that nothing of it is unpacked yet */
    FILE *f = fopen(path, "rb");
    int len;
    P im = FNA3D_Image_Load(rd, NULL, NULL, f, &pw, &ph, &len, -1, -1, 0);
    if (!im) exit(2);
    P t = FNA3D_CreateTexture2D(dev, 0, pw, ph, 1, 0);
    FNA3D_SetTextureData2D(dev, t, 0, 0, pw, ph, 0, im, len);
    FNA3D_Image_Free(im);
    fclose(f);
    return t;
}
static P grid(P from) {
    static cell cells[40 * 22];
    for (int i = 0; i < 40 * 22; i++) cells[i] = (cell){i * 53 % (pw - 8), i * 31 % (ph - 8), i % 7 ? 8 : 0, 8, 0, 0};
    P t = FNA3D_CreateTexture2D(dev, 0, 320, 176, 1, 0);
    if (!Miyoo_SetGrid(t, from, cells, 40 * 22)) { puts("FAIL: grid not accepted"); exit(1); }
    return t;
}
static void quad(float x, float y, int w, int h, float u0, float v0, float u1, float v1) {
    for (int i = 0; i < 4; i++) {
        int r = i & 1, b = i >> 1;
        v[quads * 4 + i] = (vtx){(x + r * w) / (W / 2) - 1, 1 - (y + b * h) / (H / 2), 0, 0xffffffffu, r ? u1 : u0, b ? v1 : v0};
    }
    quads++;
}
static void send(P t) {
    static int32_t el[] = {0, 2, 0, 0, 12, 4, 1, 0, 16, 1, 2, 0};
    int32_t s[7] = {1, 1, 1, 0, 0, 0, 0};
    struct { P vb; int32_t stride, n; P el; int32_t off, freq; } b = {vb, 24, 3, el, 0, 0};
    FNA3D_VerifySampler(dev, 0, t, s);
    FNA3D_SetVertexBufferData(dev, vb, 0, v, quads * 4, 24, 24, 0);
    FNA3D_ApplyVertexBufferBindings(dev, &b, 1, 1, 0);
    FNA3D_DrawIndexedPrimitives(dev, 0, 0, 0, quads * 4, 0, quads * 2, ib, 0);
    quads = 0;
}
static void picture(P art, P scenery) { /* unscaled, enlarged and shrunk */
    float c[4] = {0.3f, 0.5f, 0.1f, 1};
    FNA3D_Clear(dev, 1, c, 1, 0);
    if (scenery) { quad(0, 2, 320, 176, 0, 0, 1, 1); send(scenery); }
    quad(5, 7, pw, ph, 0, 0, 1, 1);
    quad(200, 20, 100, 150, 0, 0, 1, 1);
    quad(-300, -400, pw * 3, ph * 3, 0, 0, 1, 1);
    send(art);
}
static int check(int ok, const char *what) { if (!ok) { printf("FAIL: %s\n", what); exit(1); } return ok; }

int main(int argc, char **argv) {
    static uint32_t right[2][W * H], got[W * H];
    struct { int32_t w, h, f, s; P win; uint8_t fs; int32_t d, i, o, u; } pp = {W, H, 0, 0, NULL, 0, 0, 0, 0, 0};
    struct { int32_t x, y, w, h; float a, b; } port = {0, 0, W, H, 0, 1};
    if (argc < 2) return 2;
    path = argv[1];
    dev = FNA3D_CreateDevice(&pp, 0);
    vb = FNA3D_GenVertexBuffer(dev, 1, 0, sizeof v);
    ib = FNA3D_GenIndexBuffer(dev, 0, 0, MOST * 12);
    static uint16_t q[MOST * 6];
    for (int i = 0; i < MOST; i++) for (int k = 0; k < 6; k++) q[i * 6 + k] = i * 4 + (int[]){0, 1, 2, 3, 2, 1}[k];
    FNA3D_SetIndexBufferData(dev, ib, 0, q, sizeof q, 0);
    int32_t b[12] = {0, 5, 0, 0, 5, 0, 15, 15, 15, 15, -1, -1};
    FNA3D_SetBlendState(dev, b);
    double longest = 0;
    unsigned late = 0;
    const char *thread = getenv("FNA3D_THREAD");
    int background = !(thread && *thread == '0');
    for (int kind = 0; kind < 2; kind++) { /* sprites alone, then with scenery */
        Miyoo_Note(0, 1); /* the player steers */
        card_is(60);
        for (int alone = 0; alone < 2; alone++) { /* a picture that is not drawn again must be complete at once */
            P art = sheet(), scenery = kind ? grid(art) : NULL, target = FNA3D_CreateTexture2D(dev, 0, W, H, 1, 1);
            struct { uint8_t type; int32_t d1, d2, levels, samples; P tex, color; } to = {0, 0, 0, 1, 0, target, NULL};
            FNA3D_SetRenderTargets(dev, &to, 1, NULL, 0, 0);
            FNA3D_SetViewport(dev, &port);
            picture(art, scenery);
            FNA3D_GetTextureData2D(dev, target, 0, 0, W, H, 0, alone ? got : right[kind], sizeof got);
            if (alone) check(!memcmp(got, right[kind], sizeof got), "two pictures drawn once differ");
            FNA3D_SetRenderTargets(dev, NULL, 0, NULL, 0, 0);
            FNA3D_SetViewport(dev, &port);
            if (scenery) FNA3D_AddDisposeTexture(dev, scenery);
            FNA3D_AddDisposeTexture(dev, art);
            FNA3D_AddDisposeTexture(dev, target);
            picture(NULL, NULL);
            FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
        }
        check(raster_tiles_late == late, "a picture drawn once was left incomplete");

        P art = sheet(), scenery = kind ? grid(art) : NULL;
        int complete = 0, frames = 0;
        double begin = ms();
        for (; complete < 5 && ms() - begin < 8000; frames++) {
            double t0 = ms();
            picture(art, scenery);
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, got, sizeof got);
            double t = ms() - t0;
            if (t > longest) longest = t;
            FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
            int same = !memcmp(got, right[kind], sizeof got);
            check(same || !complete, "something disappeared again");
            complete += same;
        }
        check(complete == 5, "art never arrived");
        check(!background || raster_tiles_late > late, "nothing was late, so this shows nothing");
        check(!background || frames > 5, "complete at once, so this shows nothing");
        late = raster_tiles_late;
        FNA3D_AddDisposeTexture(dev, art); /* before its scenery */
        if (scenery) FNA3D_AddDisposeTexture(dev, scenery);

        card_is(0); /* a card that answers in time: nothing is left out */
        art = sheet();
        scenery = kind ? grid(art) : NULL;
        for (int k = 0; k < 3; k++) {
            picture(art, scenery);
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, got, sizeof got);
            FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
            check(!memcmp(got, right[kind], sizeof got), "incomplete although the card is fast");
        }
        check(raster_tiles_late == late, "late although the card is fast");
        if (scenery) FNA3D_AddDisposeTexture(dev, scenery);
        FNA3D_AddDisposeTexture(dev, art);

        Miyoo_Note(0, 4); /* a menu: complete pictures, even if they take longer */
        card_is(5);
        art = sheet();
        scenery = kind ? grid(art) : NULL;
        for (int k = 0; k < 4; k++) {
            picture(art, scenery);
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, got, sizeof got);
            FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
            check(!memcmp(got, right[kind], sizeof got), "a menu was incomplete");
        }
        check(raster_tiles_late == late, "art was late in a menu");
        if (scenery) FNA3D_AddDisposeTexture(dev, scenery);
        FNA3D_AddDisposeTexture(dev, art);
    }
    card_is(2500); /* a card that hangs: no menu waits for that */
    P stuck = sheet();
    double t0 = ms();
    picture(stuck, NULL);
    FNA3D_ReadBackbuffer(dev, 0, 0, W, H, got, sizeof got);
    FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
    double hang = ms() - t0;
    if (background) check(hang > 900 && hang < 1500, "waited too short or too long for a card that hangs");
    FNA3D_AddDisposeTexture(dev, stuck);
    late = raster_tiles_late;
    Miyoo_Note(0, 1);
    for (int k = 0; k < 40; k++) { /* art that goes away while it is being read */
        card_is(k % 8 * 7);
        P art = sheet(), scenery = k % 3 ? grid(art) : NULL;
        for (int n = k % 4; n >= 0; n--) { picture(art, scenery); FNA3D_SwapBuffers(dev, NULL, NULL, NULL); }
        FNA3D_AddDisposeTexture(dev, art);
        if (scenery) FNA3D_AddDisposeTexture(dev, scenery);
    }
    card_is(30);
    P art = sheet();
    picture(art, NULL);
    FNA3D_DestroyDevice(dev); /* with reads still to do */
    if (background) check(longest < 160, "a frame waited too long");
    fprintf(stderr, "card: longest frame %.0f ms, %u pieces late; %.0f ms in a menu while the card hangs\n", longest, late, hang);
    puts("a slow card is not waited for");
    return 0;
}
