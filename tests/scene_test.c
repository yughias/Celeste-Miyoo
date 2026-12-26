/* Checks that a 3D picture drawn in pieces equals the same picture drawn at once, whatever changes meanwhile.
 * Usage: scene_test pattern.ref write|check HASHES     run.sh writes the hashes with FNA3D_SPLIT=0 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define F(r, n, ...) extern r FNA3D_##n(__VA_ARGS__)
typedef void *P;
F(P, CreateDevice, P, uint8_t); F(void, DestroyDevice, P); F(void, SwapBuffers, P, P, P, P); F(void, Clear, P, int, P, float, int);
F(P, CreateTexture2D, P, int, int, int, int, uint8_t); F(void, SetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, GetTextureData2D, P, P, int, int, int, int, int, P, int); F(void, AddDisposeTexture, P, P); F(void, ReadBackbuffer, P, int, int, int, int, P, int);
F(P, Image_Load, P, P, P, P, int *, int *, int *, int, int, uint8_t); F(void, Image_Free, P);
F(P, GenVertexBuffer, P, uint8_t, int, int); F(void, AddDisposeVertexBuffer, P, P); F(void, SetVertexBufferData, P, P, int, P, int, int, int, int);
F(void, ApplyVertexBufferBindings, P, P, int, uint8_t, int); F(void, VerifySampler, P, int, P, P); F(void, SetBlendState, P, P);
F(void, DrawPrimitives, P, int, int, int); F(P, GenDepthStencilRenderbuffer, P, int, int, int, int); F(void, AddDisposeRenderbuffer, P, P);
F(void, SetDepthStencilState, P, P); F(void, SetRenderTargets, P, P, int, P, int, uint8_t); F(void, SetViewport, P, P);

enum { W = 640, H = 360, TRIS = 1500, FRAMES = 400, STILL = 80 };
typedef struct { float x, y, z; uint32_t c; float u, v; } vtx;
static P billboards;
static P dev, scene, depth, small, tex, pattern, fixed, dynamic;
static unsigned seed;
static int R(int n) { seed = seed * 1664525u + 1013904223u; return (int)(seed >> 8) % n; }
static int32_t rd(P f, char *b, int32_t n) { return (int32_t)fread(b, 1, n, f); }
static uint32_t px[W * H];
static uint64_t hash(void) {
    uint64_t h = 1469598103934665603u;
    for (int i = 0; i < W * H; i++) h = (h ^ px[i]) * 1099511628211u;
    return h;
}
static void target(P t, P z) {
    struct { uint8_t type; int32_t a, b, l, m; P tex, col; } b = {0, 0, 0, 1, 0, t, NULL};
    struct { int32_t x, y, w, h; float a, b; } vp = {0, 0, W, H, 0, 1};
    FNA3D_SetRenderTargets(dev, t ? &b : NULL, t != NULL, z, 3, 0);
    FNA3D_SetViewport(dev, &vp);
}
static void state(int z, int src, int dst, P t) {
    uint8_t s[64] = {z, z, 0, 0, 3};
    int32_t b[12] = {src, dst, 0, src, dst, 0, 15, 15, 15, 15, -1, -1}, m[7] = {1, 1, 1, 0, 0, 0, 0};
    FNA3D_SetDepthStencilState(dev, s);
    FNA3D_SetBlendState(dev, b);
    FNA3D_VerifySampler(dev, 0, t, m);
}
static void use(P vb) {
    static int32_t el[] = {0, 2, 0, 0, 12, 4, 1, 0, 16, 1, 2, 0};
    struct { P vb; int32_t stride, n; P el; int32_t off, freq; } b = {vb, 24, 3, el, 0, 0};
    FNA3D_ApplyVertexBufferBindings(dev, &b, 1, 1, 0);
}
static void triangles(vtx *v, int n) {
    for (int i = 0; i < n; i++) {
        float x = R(1000) / 500.f - 1, y = R(1000) / 500.f - 1;
        for (int k = 0; k < 3; k++) v[i * 3 + k] = (vtx){x + R(100) / 300.f, y + R(100) / 300.f, R(1000) / 1000.f, 0xff000000u | (uint32_t)R(1 << 24), R(100) / 100.f, R(100) / 100.f};
    }
}
static void fill_texture(void) {
    uint32_t d[32 * 32];
    for (int i = 0; i < 32 * 32; i++) d[i] = 0xff000000u | (uint32_t)R(1 << 24);
    FNA3D_SetTextureData2D(dev, tex, 0, 0, 32, 32, 0, d, sizeof d);
}
static void clear(int what, float r) { float c[4] = {r, 0.2f, 0.4f, 1}; FNA3D_Clear(dev, what, c, 1, 0); }
static void cover(P t) {
    vtx v[6];
    for (int i = 0; i < 6; i++) {
        int k = (int[]){0, 1, 2, 3, 2, 1}[i];
        v[i] = (vtx){k & 1 ? 1 : -1, k >> 1 ? -1 : 1, 0, 0xffffffffu, k & 1, k >> 1};
    }
    state(0, 0, 1, t);
    FNA3D_SetVertexBufferData(dev, dynamic, 0, v, 6, 24, 24, 0);
    use(dynamic);
    FNA3D_DrawPrimitives(dev, 0, 0, 2);
}
static P new_target(P *z) { P t = FNA3D_CreateTexture2D(dev, 0, W, H, 1, 1); *z = FNA3D_GenDepthStencilRenderbuffer(dev, W, H, 3, 0); return t; }

int main(int argc, char **argv) {
    static vtx v[TRIS * 3];
    static uint64_t want[FRAMES + 1 + FRAMES / 50];
    struct { int32_t w, h, f, s; P win; uint8_t fs; int32_t d, i, o, u; } pp = {W, H, 0, 0, NULL, 0, 3, 0, 0, 0};
    if (argc < 4) return 2;
    int check = !strcmp(argv[2], "check"), pw, ph, len, reads = 0, late = 0, last = 0, changed = 0;
    if (check) {
        FILE *f = fopen(argv[3], "rb");
        if (!f || fread(want, sizeof want, 1, f) != 1) return 2;
        fclose(f);
    }
    dev = FNA3D_CreateDevice(&pp, 0);
    FILE *f = fopen(argv[1], "rb");
    P im = FNA3D_Image_Load(rd, NULL, NULL, f, &pw, &ph, &len, -1, -1, 0);
    fclose(f);
    pattern = FNA3D_CreateTexture2D(dev, 0, pw, ph, 1, 0);
    FNA3D_SetTextureData2D(dev, pattern, 0, 0, pw, ph, 0, im, len);
    FNA3D_Image_Free(im);
    seed = 5;
    scene = new_target(&depth);
    small = FNA3D_CreateTexture2D(dev, 0, 64, 64, 1, 1);
    tex = FNA3D_CreateTexture2D(dev, 0, 32, 32, 1, 0);
    fill_texture();
    fixed = FNA3D_GenVertexBuffer(dev, 0, 0, sizeof v);
    billboards = FNA3D_GenVertexBuffer(dev, 0, 0, 90 * 24);
    dynamic = FNA3D_GenVertexBuffer(dev, 1, 0, sizeof v);
    triangles(v, TRIS);
    FNA3D_SetVertexBufferData(dev, fixed, 0, v, TRIS * 3, 24, 24, 0);
    for (int frame = 1; frame <= FRAMES + STILL; frame++) {
        int still = frame > FRAMES;
        if (still) seed = 77; /* the same picture from here on */
        int event = still ? 99 : R(12), order = R(2);
        if (frame % 50 == 0 && !still) { /* a level: no 3D picture for a while */
            for (int i = 0; i < 3; i++) { target(NULL, NULL); clear(3, 0.5f); FNA3D_SwapBuffers(dev, NULL, NULL, NULL); }
        }
        target(small, NULL);
        clear(1, frame % 7 / 7.f * !still);
        target(scene, depth);
        clear(7, 0);
        if (R(2)) clear(3, 0.3f);
        if (order) { /* a long draw that keeps the next one waiting */
            triangles(v, 1200);
            FNA3D_SetVertexBufferData(dev, dynamic, 0, v, 3600, 24, 24, 0);
            state(1, 0, 1, pattern);
            use(dynamic);
            FNA3D_DrawPrimitives(dev, 0, 0, 1200);
        }
        state(1, 0, 1, pattern);
        use(fixed);
        FNA3D_DrawPrimitives(dev, 0, R(50) * 3, TRIS - 50);
        if (event == 0) fill_texture(); /* between two draws of the picture */
        triangles(v, 300);
        FNA3D_SetVertexBufferData(dev, dynamic, 0, v, 900, 24, 24, 0);
        state(1, 4, 5, tex);
        use(dynamic);
        FNA3D_DrawPrimitives(dev, 0, 0, 300);
        triangles(v, 30);
        FNA3D_SetVertexBufferData(dev, billboards, 0, v, 90, 24, 24, 0); /* a fixed buffer, yet new in every frame */
        use(billboards);
        FNA3D_DrawPrimitives(dev, 0, 0, 30);
        use(dynamic);
        if (event == 1) { /* the picture uses another target, which then changes */
            state(1, 0, 1, small);
            FNA3D_DrawPrimitives(dev, 0, 0, 300);
            target(small, NULL);
            clear(1, 0.9f);
        }
        if (event == 2) {
            target(NULL, NULL);
            cover(scene);
            target(scene, depth); /* used, then drawn on */
            triangles(v, 20);
            FNA3D_SetVertexBufferData(dev, dynamic, 0, v, 60, 24, 24, 0);
            state(1, 0, 1, tex);
            FNA3D_DrawPrimitives(dev, 0, 0, 20);
        }
        target(NULL, NULL);
        cover(scene);
        if (frame % 50 == 0 && !still) { /* after the level, the old picture must not come back */
            FNA3D_ReadBackbuffer(dev, 0, 0, W, H, px, sizeof px);
            uint64_t *h = &want[FRAMES + frame / 50];
            if (!check) *h = hash();
            else if (*h != hash()) { printf("FAIL: an old picture is shown in frame %d\n", frame); return 1; }
        }
        if (event == 3) fill_texture();
        if (event == 4) { FNA3D_AddDisposeTexture(dev, tex); tex = FNA3D_CreateTexture2D(dev, 0, 32, 32, 1, 0); fill_texture(); }
        if (event == 5) { triangles(v, TRIS); FNA3D_SetVertexBufferData(dev, fixed, 0, v, TRIS * 3, 24, 24, 0); }
        if (event == 6) { FNA3D_AddDisposeVertexBuffer(dev, fixed); fixed = FNA3D_GenVertexBuffer(dev, 0, 0, sizeof v); triangles(v, TRIS); FNA3D_SetVertexBufferData(dev, fixed, 0, v, TRIS * 3, 24, 24, 0); }
        int read = !still && (R(6) == 0 || event == 1 || (changed && R(2)));
        changed = event >= 3 && event <= 6;
        if (read || (!check && !still)) {
            FNA3D_GetTextureData2D(dev, scene, 0, 0, W, H, 0, px, sizeof px);
            uint64_t h = hash();
            if (!check) want[frame - 1] = h;
            else { /* must be the picture of this frame or of a recent one, never older than one seen before */
                int k = frame;
                while (k > last && k > 0 && want[k - 1] != h) k--;
                if (k <= 0 || want[k - 1] != h) { printf("FAIL: the picture in frame %d (event %d) matches none since frame %d\n", frame, event, last); return 1; }
                late += k < frame;
                last = k;
                reads++;
            }
        }
        if (event == 7) { FNA3D_AddDisposeTexture(dev, scene); FNA3D_AddDisposeRenderbuffer(dev, depth); scene = new_target(&depth); }
        FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
        if (still && check) usleep(3000);
    }
    /* shown without anyone asking for it */
    target(NULL, NULL);
    cover(scene);
    FNA3D_ReadBackbuffer(dev, 0, 0, W, H, px, sizeof px);
    if (!check) want[FRAMES] = hash();
    else if (want[FRAMES] != hash()) { puts("FAIL: the last picture was not shown"); return 1; }
    FNA3D_DestroyDevice(dev);
    if (!check) {
        f = fopen(argv[3], "wb");
        fwrite(want, sizeof want, 1, f);
        fclose(f);
    } else {
        if (getenv("EXPECT_LATE") && late < 10) { puts("FAIL: pictures were never split over frames"); return 1; }
        printf("3D pictures agree: %d compared, %d from an earlier frame\n", reads, late);
    }
    return 0;
}
