/* Checks that a grid of pieces drawn as one sprite equals the same pieces drawn one by one, and compares their speed.
 * Usage: grid_test pattern.ref     prints a checksum that must be the same on every processor */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define F(r, n, ...) extern r FNA3D_##n(__VA_ARGS__)
typedef void *P;
F(P, CreateDevice, P, uint8_t); F(void, DestroyDevice, P); F(void, SwapBuffers, P, P, P, P); F(void, Clear, P, int, P, float, int);
F(P, CreateTexture2D, P, int, int, int, int, uint8_t); F(void, SetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, AddDisposeTexture, P, P); F(void, ReadBackbuffer, P, int, int, int, int, P, int);
F(P, Image_Load, P, P, P, P, int *, int *, int *, int, int, uint8_t); F(void, Image_Free, P);
F(P, GenVertexBuffer, P, uint8_t, int, int); F(P, GenIndexBuffer, P, uint8_t, int, int);
F(void, SetVertexBufferData, P, P, int, P, int, int, int, int); F(void, SetIndexBufferData, P, P, int, P, int, int);
F(void, ApplyVertexBufferBindings, P, P, int, uint8_t, int); F(void, VerifySampler, P, int, P, P); F(void, SetBlendState, P, P);
F(void, DrawIndexedPrimitives, P, int, int, int, int, int, int, P, int);
typedef struct { int16_t x, y; uint8_t w, h, dx, dy; } cell;
extern int32_t Miyoo_SetGrid(P, P, const cell *, int32_t);

enum { W = 320, H = 180, COLS = 45, ROWS = 26, MOST = 2048 };
typedef struct { float x, y, z; uint32_t c; float u, v; } vtx;
static P dev, vb, ib;
static unsigned seed = 7;
static int R(int n) { seed = seed * 1664525u + 1013904223u; return (int)(seed >> 8) % n; }
static int32_t rd(P f, char *b, int32_t n) { return (int32_t)fread(b, 1, n, f); }
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static vtx v[MOST * 4];
static int quads;
static void quad(float x, float y, int w, int h, int sx, int sy, int tw, int th, uint32_t c) {
    for (int i = 0; i < 4; i++) {
        int r = i & 1, b = i >> 1;
        v[quads * 4 + i] = (vtx){(x + r * w) / (W / 2) - 1, 1 - (y + b * h) / (H / 2), 0, c, (float)(sx + r * w) / tw, (float)(sy + b * h) / th};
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
static void clear(void) { float c[4] = {0.3f, 0.5f, 0.1f, 1}; FNA3D_Clear(dev, 1, c, 1, 0); }
static void blend(int src, int dst) { int32_t b[12] = {src, dst, 0, src, dst, 0, 15, 15, 15, 15, -1, -1}; FNA3D_SetBlendState(dev, b); }

int main(int argc, char **argv) {
    static uint32_t one[W * H], other[W * H];
    static cell cells[COLS * ROWS];
    struct { int32_t w, h, f, s; P win; uint8_t fs; int32_t d, i, o, u; } pp = {W, H, 0, 0, NULL, 0, 0, 0, 0, 0};
    if (argc < 2) return 2;
    dev = FNA3D_CreateDevice(&pp, 0);
    FILE *f = fopen(argv[1], "rb");
    int pw, ph, len;
    P im = FNA3D_Image_Load(rd, NULL, NULL, f, &pw, &ph, &len, -1, -1, 0);
    if (!im) return 2;
    P sheet = FNA3D_CreateTexture2D(dev, 0, pw, ph, 1, 0);
    FNA3D_SetTextureData2D(dev, sheet, 0, 0, pw, ph, 0, im, len);
    FNA3D_Image_Free(im);
    fclose(f);
    vb = FNA3D_GenVertexBuffer(dev, 1, 0, sizeof v);
    ib = FNA3D_GenIndexBuffer(dev, 0, 0, MOST * 12);
    static uint16_t q[MOST * 6];
    for (int i = 0; i < MOST; i++) for (int k = 0; k < 6; k++) q[i * 6 + k] = i * 4 + (int[]){0, 1, 2, 3, 2, 1}[k];
    FNA3D_SetIndexBufferData(dev, ib, 0, q, sizeof q, 0);
    uint64_t hash = 1469598103934665603u;
    double single = 0, whole = 0;
    for (int round = 0; round < 60; round++) {
        int cols = round % 3 ? 1 + R(COLS) : COLS, rows = round % 3 ? 1 + R(ROWS) : ROWS;
        for (int i = 0; i < cols * rows; i++) {
            int w = R(8) ? 8 : R(9), h = R(8) ? 8 : 1 + R(8);
            cells[i] = (cell){R(pw - 8), R(ph - 8), R(6) || round % 2 ? w : 0, h, R(9 - w), R(9 - h)};
        }
        P grid = FNA3D_CreateTexture2D(dev, 0, cols * 8, rows * 8, 1, 0);
        if (!Miyoo_SetGrid(grid, sheet, cells, cols * rows) || Miyoo_SetGrid(grid, sheet, cells, cols * rows)) { puts("FAIL: grid not accepted once"); return 1; }
        for (int pass = 0; pass < 6; pass++) {
            float x = R(60) - 40 + R(4) * 0.23f, y = R(40) - 30 + R(4) * 0.23f; /* not a half: that is a tie between two pixels */
            uint32_t c = R(2) ? 0xffffffffu : R(256) * 0x01010101u;
            blend(0, pass % 3 ? 5 : 0);
            clear();
            FNA3D_ReadBackbuffer(dev, 0, 0, 1, 1, one, 4);
            double t0 = ms();
            for (int i = 0; i < cols * rows; i++) {
                const cell *e = &cells[i];
                if (e->w) quad(x + i % cols * 8 + e->dx, y + i / cols * 8 + e->dy, e->w, e->h, e->x, e->y, pw, ph, c);
            }
            send(sheet);
            FNA3D_ReadBackbuffer(dev, 0, 0, 1, 1, one, 4);
            double t1 = ms();
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, one, sizeof one);
            clear();
            FNA3D_ReadBackbuffer(dev, 0, 0, 1, 1, other, 4);
            double t2 = ms();
            quad(x, y, cols * 8, rows * 8, 0, 0, cols * 8, rows * 8, c);
            send(grid);
            FNA3D_ReadBackbuffer(dev, 0, 0, 1, 1, other, 4);
            if (pass && cols == COLS && rows == ROWS) { single += t1 - t0; whole += ms() - t2; }
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, other, sizeof other);
            for (int i = 0; i < W * H; i++) {
                if (one[i] != other[i]) { printf("FAIL round %d pass %d at %d,%d: %08x, one by one %08x\n", round, pass, i % W, i / W, other[i], one[i]); return 1; }
                hash = (hash ^ one[i]) * 1099511628211u;
            }
        }
        FNA3D_AddDisposeTexture(dev, grid);
        FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
    }
    /* a sheet that goes away before its grid */
    for (int i = 0; i < 8; i++) cells[i] = (cell){i * 8, 0, 8, 8, 0, 0};
    P grid = FNA3D_CreateTexture2D(dev, 0, 32, 16, 1, 0);
    Miyoo_SetGrid(grid, sheet, cells, 8);
    FNA3D_AddDisposeTexture(dev, sheet);
    quad(0, 0, 32, 16, 0, 0, 32, 16, 0xffffffffu);
    send(grid);
    FNA3D_AddDisposeTexture(dev, grid);
    FNA3D_DestroyDevice(dev);
    fprintf(stderr, "grid: %.3f ms one by one, %.3f ms whole\n", single / 100, whole / 100);
    printf("grids agree: %016llx\n", (unsigned long long)hash);
    return 0;
}
