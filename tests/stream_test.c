/* Sends a random stream of drawing calls and prints a checksum of everything read back.
 * run.sh compares it with threading and the flat fast path on and off. Usage: stream_test pattern.ref SEED */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define F(r, n, ...) extern r FNA3D_##n(__VA_ARGS__)
typedef void *P;
F(P, CreateDevice, P, uint8_t); F(void, DestroyDevice, P); F(void, SwapBuffers, P, P, P, P); F(void, Clear, P, int, P, float, int);
F(P, CreateTexture2D, P, int, int, int, int, uint8_t); F(void, SetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, GetTextureData2D, P, P, int, int, int, int, int, P, int); F(void, AddDisposeTexture, P, P); F(void, ReadBackbuffer, P, int, int, int, int, P, int);
F(P, Image_Load, P, P, P, P, int *, int *, int *, int, int, uint8_t); F(void, Image_Free, P);
F(P, GenVertexBuffer, P, uint8_t, int, int); F(P, GenIndexBuffer, P, uint8_t, int, int); F(void, AddDisposeVertexBuffer, P, P);
F(void, SetVertexBufferData, P, P, int, P, int, int, int, int); F(void, SetIndexBufferData, P, P, int, P, int, int);
F(void, ApplyVertexBufferBindings, P, P, int, uint8_t, int); F(void, VerifySampler, P, int, P, P); F(void, SetBlendState, P, P);
F(void, DrawIndexedPrimitives, P, int, int, int, int, int, int, P, int); F(void, DrawPrimitives, P, int, int, int);
F(P, GenDepthStencilRenderbuffer, P, int, int, int, int); F(void, AddDisposeRenderbuffer, P, P); F(void, SetDepthStencilState, P, P);
F(void, SetRenderTargets, P, P, int, P, int, uint8_t); F(void, SetViewport, P, P);

enum { W = 160, H = 90, TEX = 4, RTS = 3, QUADS = 24 };
typedef struct { float x, y, z; uint32_t c; float u, v; } vtx;
static P dev, tex[TEX], rt[RTS], zb[RTS], vb[3], ib[2], pattern;
static int tw[TEX], th[TEX], pw, ph;
static unsigned seed;
static int R(int n) { seed = seed * 1664525u + 1013904223u; return (int)(seed >> 8) % n; }
static uint32_t colour(void) { return (uint32_t)R(1 << 16) << 16 | (uint32_t)R(1 << 16); }
static uint64_t hash = 1469598103934665603u;
static void add_hash(const uint32_t *p, int n) { for (int i = 0; i < n; i++) hash = (hash ^ p[i]) * 1099511628211u; }
static int32_t rd(P f, char *b, int32_t n) { return (int32_t)fread(b, 1, n, f); }
static float cx(float x) { return x / (W / 2) - 1; }
static float cy(float y) { return 1 - y / (H / 2); }

static void target(int i) {
    struct { uint8_t type; int32_t a, b, l, m; P tex, col; } t = {0, 0, 0, 1, 0, i < RTS ? rt[i] : NULL, NULL};
    struct { int32_t x, y, w, h; float a, b; } vp = {0, 0, W, H, 0, 1};
    FNA3D_SetRenderTargets(dev, i < RTS ? &t : NULL, i < RTS, i < RTS ? zb[i] : NULL, 3, 0);
    FNA3D_SetViewport(dev, &vp);
}
static void depth(int on, int write, int func) { uint8_t s[64] = {on, write, 0, 0, func}; FNA3D_SetDepthStencilState(dev, s); }
static void blend_full(int src, int dst, int func, int asrc, int adst, int afunc, int mask) { int32_t b[12] = {src, dst, func, asrc, adst, afunc, mask, 15, 15, 15, -1, -1}; FNA3D_SetBlendState(dev, b); }
static void blend(int src, int dst) { blend_full(src, dst, 0, src, dst, 0, 15); }
static void sampler(P t) { int32_t s[7] = {1, 1, 1, 0, 0, 0, 0}; FNA3D_VerifySampler(dev, 0, t, s); }
static void clear(int what, uint32_t c, float z) {
    float f[4];
    for (int i = 0; i < 4; i++) f[i] = (c >> i * 8 & 255) / 255.f;
    FNA3D_Clear(dev, what, f, z, 0);
}
static void new_tex(int i) {
    tw[i] = 1 + R(40); th[i] = 1 + R(40);
    tex[i] = FNA3D_CreateTexture2D(dev, 0, tw[i], th[i], 1, 0);
    uint32_t *d = malloc(tw[i] * th[i] * 4);
    for (int k = 0; k < tw[i] * th[i]; k++) d[k] = R(3) ? colour() : R(2) ? 0 : 0xff102030u;
    FNA3D_SetTextureData2D(dev, tex[i], 0, 0, tw[i], th[i], 0, d, tw[i] * th[i] * 4);
    free(d);
}
static void quad(vtx *v, float x, float y, float w, float h, const float uv[4], uint32_t c, float z) {
    for (int i = 0; i < 4; i++) v[i] = (vtx){cx(x + (i & 1) * w), cy(y + (i >> 1) * h), z, c, uv[(i & 1) * 2], uv[(i >> 1) * 2 + 1]};
}
static void send(int which, vtx *v, int quads) { /* 0 dynamic, 1 fixed, 2 dynamic without indices */
    int32_t el[] = {0, 2, 0, 0, 12, 4, 1, 0, 16, 1, 2, 0};
    int skip = which == 0 ? R(5) : 0;
    struct { P vb; int32_t stride, n; P el; int32_t off, freq; } b = {vb[which], 24, 3, el, 0, 0};
    if (which == 2) {
        vtx flat[6] = {v[0], v[1], v[2], v[3], v[2], v[1]};
        FNA3D_SetVertexBufferData(dev, vb[2], 0, flat, 6, 24, 24, 0);
        FNA3D_ApplyVertexBufferBindings(dev, &b, 1, 1, 0);
        FNA3D_DrawPrimitives(dev, 0, 0, 2);
        return;
    }
    FNA3D_SetVertexBufferData(dev, vb[which], skip * 96, v, quads * 4, 24, 24, 0);
    int dyn = R(2);
    if (dyn) {
        uint16_t q[QUADS * 6];
        for (int i = 0; i < quads; i++) for (int k = 0; k < 6; k++) q[i * 6 + k] = i * 4 + (int[]){0, 1, 2, 3, 2, 1}[k];
        FNA3D_SetIndexBufferData(dev, ib[1], 24, q, quads * 12, 0);
    }
    if (R(2)) b.off = skip; else b.off = 0;
    int32_t off = b.off * 4;
    b.off = off;
    FNA3D_ApplyVertexBufferBindings(dev, &b, 1, 1, 0);
    FNA3D_DrawIndexedPrimitives(dev, 0, skip * 4 - off, 0, quads * 4, dyn ? 12 : 0, quads * 2, ib[dyn], 0);
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)

int main(int argc, char **argv) {
    static const float unit[4] = {0, 0, 1, 1};
    static uint32_t px[W * H];
    struct { int32_t w, h, f, s; P win; uint8_t fs; int32_t d, i, o, u; } pp = {W, H, 0, 0, NULL, 0, 3, 0, 0, 0};
    if (argc < 3) return 2;
    dev = FNA3D_CreateDevice(&pp, 0);
    FILE *f = fopen(argv[1], "rb");
    int len;
    P im = FNA3D_Image_Load(rd, NULL, NULL, f, &pw, &ph, &len, -1, -1, 0);
    CHECK(im, "pattern");
    pattern = FNA3D_CreateTexture2D(dev, 0, pw, ph, 1, 0);
    FNA3D_SetTextureData2D(dev, pattern, 0, 0, pw, ph, 0, im, len);
    FNA3D_Image_Free(im);
    fclose(f);
    for (int i = 0; i < RTS; i++) { rt[i] = FNA3D_CreateTexture2D(dev, 0, W, H, 1, 1); zb[i] = i ? FNA3D_GenDepthStencilRenderbuffer(dev, W, H, 3, 0) : NULL; }
    for (int i = 0; i < 3; i++) vb[i] = FNA3D_GenVertexBuffer(dev, i != 1, 0, 64 * 96);
    for (int i = 0; i < 2; i++) ib[i] = FNA3D_GenIndexBuffer(dev, i, 0, 64 * 12 + 24);
    uint16_t q[64 * 6];
    for (int i = 0; i < 64; i++) for (int k = 0; k < 6; k++) q[i * 6 + k] = i * 4 + (int[]){0, 1, 2, 3, 2, 1}[k];
    FNA3D_SetIndexBufferData(dev, ib[0], 0, q, sizeof q, 0);
    vtx v[QUADS * 4];

    /* a layer is only skipped while it is really empty */
    seed = 1;
    for (int step = 0; step < 4; step++) {
        blend(0, 5);
        depth(0, 0, 3);
        target(0);
        clear(1, 0, 1);
        sampler(NULL);
        if (step & 1) { quad(v, 40, 20, 5, 5, unit, 0xff0000ffu, 0); send(0, v, 1); }
        if (step == 2) { uint32_t dot = 0xff0000ffu; FNA3D_SetTextureData2D(dev, rt[0], 42, 22, 1, 1, 0, &dot, 4); }
        target(RTS);
        clear(3, 0xff112233u, 1);
        depth(step > 1, 1, 3);
        sampler(rt[0]);
        quad(v, 0, 0, W, H, unit, 0xffffffffu, 0);
        send(0, v, 1);
        FNA3D_ReadBackbuffer(dev, 0, 0, W, H, px, sizeof px);
        CHECK(px[22 * W + 42] == (step ? 0xff0000ffu : 0xff112233u) && px[50 * W + 50] == 0xff112233u, "layer step %d: %08x", step, px[22 * W + 42]);
        sampler(NULL);
        if (step > 1) { /* the layer must still have written its depth */
            quad(v, 60, 60, 9, 9, unit, 0xff00ff00u, 0.5f);
            send(0, v, 1);
            FNA3D_ReadBackbuffer(dev, 64, 64, 1, 1, px, 4);
            CHECK(px[0] == 0xff112233u, "depth of an empty layer: %08x", px[0]);
        }
    }

    /* depth stays right when a shape exactly covers one half of a shared draw */
    blend(0, 1);
    sampler(NULL);
    for (int round = 0; round < 60; round++) {
        target(1);
        depth(1, 1, 3);
        clear(3, 0xff000000u, 1);
        for (int i = 0; i < QUADS; i++) quad(v + i * 4, 0, 0, W - 1, H - 1, unit, 0xff0000ffu, 0.1f); /* leaves old values behind */
        send(0, v, QUADS);
        clear(3, 0xff000000u, 0.5f);
        /* busy work too flat to be shared, so that the other thread is free and waiting for the next draw */
        struct { int32_t x, y, w, h; float a, b; } strip = {0, 0, W, 8, 0, 1};
        FNA3D_SetViewport(dev, &strip);
        depth(0, 0, 3);
        for (int i = 0; i < QUADS; i++) quad(v + i * 4, 0, 0, W, H, unit, 0xff000000u, 0);
        for (int i = 0; i < 20; i++) send(0, v, QUADS);
        target(1);
        depth(1, 1, 3);
        int low = round & 1;
        quad(v, 0, low * H / 2, W, H / 2, unit, 0xff00ff00u, 0.25f);
        send(0, v, 1);
        quad(v, 10, 10 + low * H / 2, 20, 20, unit, 0xffff0000u, 0.2f); /* sloped, so tested pixel by pixel */
        v[1].z = v[3].z = 0.22f;
        send(0, v, 1);
        FNA3D_GetTextureData2D(dev, rt[1], 0, 0, W, H, 0, px, sizeof px);
        int row = 20 + low * H / 2;
        CHECK(px[row * W + 20] == 0xffff0000u && px[row * W + 80] == 0xff00ff00u, "round %d: %08x %08x", round, px[row * W + 20], px[row * W + 80]);
    }

    seed = (unsigned)atoi(argv[2]);
    for (int i = 0; i < TEX; i++) new_tex(i);
    int now = 0;
    target(0);
    for (int step = 0; step < 6000; step++) {
        int what = R(100);
        if (what < 6) target(now = R(RTS + 1));
        else if (what < 9) clear(1 + R(3), R(3) ? colour() : 0, R(4) * 0.5f > 1 ? 1 : R(3) * 0.5f);
        else if (what < 11) { int i = R(TEX); FNA3D_AddDisposeTexture(dev, tex[i]); new_tex(i); }
        else if (what < 13) { int i = R(TEX); uint32_t c = colour(); FNA3D_SetTextureData2D(dev, tex[i], R(tw[i]), R(th[i]), 1, 1, 0, &c, 4); }
        else if (what < 14 && now != 2) { FNA3D_AddDisposeRenderbuffer(dev, zb[2]); zb[2] = FNA3D_GenDepthStencilRenderbuffer(dev, W, H, 3, 0); }
        else if (what < 15) { FNA3D_AddDisposeVertexBuffer(dev, vb[0]); vb[0] = FNA3D_GenVertexBuffer(dev, 1, 0, 64 * 96); }
        else if (what < 17) { FNA3D_GetTextureData2D(dev, rt[R(RTS)], 0, 0, W, H, 0, px, sizeof px); add_hash(px, W * H); }
        else if (what < 19 && now < RTS) { /* layers copied whole, as the game's blur does, with and without a clear before */
            static const int modes[3][2] = {{0, 5}, {0, 1}, {0, 0}};
            int from = now, m = R(3);
            for (int k = R(3); k >= 0; k--) {
                int to = (from + 1 + R(RTS - 1)) % RTS;
                target(now = to);
                if (R(3)) clear(1, R(4) ? 0 : colour(), 1);
                if (!R(4)) clear(1, 0, 1);
                blend(modes[m][0], modes[m][1]);
                depth(0, 0, 3);
                sampler(rt[from]);
                quad(v, 0, 0, W, H, unit, R(8) ? 0xffffffffu : colour(), 0);
                send(R(3), v, 1);
                from = to;
            }
        }
        else if (what < 24 && now < RTS) { /* a layer with little in it, as the game's HUD: moved, stretched, mirrored or in part */
            static const int modes[5][2] = {{0, 5}, {4, 5}, {0, 0}, {4, 0}, {0, 3}};
            int from = now, m = R(5);
            clear(1, 0, 1);
            blend(0, 5);
            depth(0, 0, 3);
            for (int k = R(4); k > 0; k--) {
                sampler(R(2) ? tex[R(TEX)] : NULL);
                quad(v, R(W) - 10, R(H) - 10, 1 + R(30), 1 + R(20), unit, 0xffffffffu, 0);
                if (!R(4)) v[1].y += 0.1f, v[3].y += 0.1f;
                send(R(3), v, 1);
            }
            if (!R(5)) { uint32_t c = colour(); FNA3D_SetTextureData2D(dev, rt[from], R(W), R(H), 1, 1, 0, &c, 4); }
            for (int k = R(3); k >= 0; k--) {
                target(now = (from + 1 + R(RTS)) % (RTS + 1));
                blend(modes[m][0], modes[m][1]);
                int whole = R(2);
                depth(whole && R(2), R(2), 3); /* stretched ones may round differently in the general path */
                sampler(rt[from]);
                float a = R(2) ? 0 : R(W) / (float)W, c = R(2) ? 1 : R(W) / (float)W, b = R(2) ? 0 : R(H) / (float)H, d = R(2) ? 1 : R(H) / (float)H;
                float uv[4] = {R(2) ? a : c, b, c, R(2) ? d : b};
                if (uv[0] == uv[2]) uv[0] = a;
                if (uv[1] == uv[3]) uv[3] = d;
                if (whole) quad(v, 0, 0, W, H, unit, R(4) ? 0xffffffffu : colour(), 0);
                else quad(v, R(40) - 20 + R(4) * 0.25f, R(40) - 20, W / 2 + R(W), H / 2 + R(H), uv, 0xffffffffu, 0);
                send(R(3), v, 1);
            }
        }
        else if (what < 20) { FNA3D_ReadBackbuffer(dev, 0, 0, W, H, px, sizeof px); add_hash(px, W * H); FNA3D_SwapBuffers(dev, NULL, NULL, NULL); }
        else {
            static const int modes[6][2] = {{0, 5}, {0, 1}, {4, 0}, {6, 1}, {4, 5}, {0, 0}};
            int m = R(6), n = 1 + R(QUADS), layer = R(RTS), t = R(TEX), kind = R(6), which = R(3);
            if (R(4)) blend(modes[m][0], modes[m][1]);
            else { static const int more[6][6] = {{0, 0, 2, 1, 0, 0}, {0, 0, 0, 1, 0, 0}, {0, 0, 1, 0, 0, 0}, {0, 5, 0, 1, 0, 0}, {2, 3, 3, 0, 1, 4}, {0, 0, 0, 0, 0, 0}};
                const int *q = more[m]; blend_full(q[0], q[1], q[2], q[3], q[4], q[5], R(2) ? 15 : R(16)); }
            int tested = R(3) > 0;
            depth(tested, R(2), R(3) ? 3 : R(8));
            if (which == 2) n = 1;
            sampler(kind == 0 ? NULL : kind == 1 ? NULL : kind == 2 ? (layer == now ? NULL : rt[layer]) : kind == 3 ? pattern : tex[t]);
            for (int i = 0; i < n; i++) {
                float z = R(5) * 0.25f;
                uint32_t c = R(2) ? 0xffffffffu : colour();
                if (kind < 2) { quad(v + i * 4, R(W), R(H), R(60) + 0.3f, R(40) + 0.3f, unit, c, z); if (kind) { float dx = R(9) * 0.05f, dy = R(9) * 0.05f; for (int k = 0; k < 2; k++) { v[i * 4 + k].x += dx; v[i * 4 + k * 2].y += dy; } } }
                else if (kind == 2) quad(v + i * 4, R(4) ? 0 : R(9) - 4, 0, W, H, unit, c, z);
                else {
                    int w = kind == 3 ? pw : tw[t], h = kind == 3 ? ph : th[t], sw = 1 + R(w < 60 ? w : 60), sh = 1 + R(h < 60 ? h : 60), x = R(w - sw + 1), y = R(h - sh + 1), k = 1 + R(3);
                    float uv[4] = {(float)x / w, (float)y / h, (float)(x + sw) / w, (float)(y + sh) / h};
                    if (R(2)) { float a = uv[0]; uv[0] = uv[2]; uv[2] = a; }
                    quad(v + i * 4, R(W + 20) - 20, R(H + 20) - 20, sw * k, sh * k, uv, c, z);
                    if (!tested && R(3)) { /* turned, such as the dust */
                        float ox = R(W), oy = R(H), size = (3 + R(12)) * 0.93f, co = 0.6f + R(5) * 0.0713f, si = (R(2) ? 1 : -1) * 0.531f;
                        for (int q = 0; q < 4; q++) {
                            float x1 = ((q & 1) - 0.47f) * size, y1 = ((q >> 1) - 0.52f) * size;
                            v[i * 4 + q].x = cx(ox + x1 * co - y1 * si);
                            v[i * 4 + q].y = cy(oy + x1 * si + y1 * co);
                        }
                    }
                }
                if (!R(6)) { /* sloped in depth: always the 3D path */
                    float a = R(100) * 0.01f, b = R(100) * 0.01f;
                    v[i * 4].z = v[i * 4 + 2].z = a;
                    v[i * 4 + 1].z = v[i * 4 + 3].z = b;
                }
            }
            send(which, v, n);
        }
    }
    for (int i = 0; i < RTS; i++) { FNA3D_GetTextureData2D(dev, rt[i], 0, 0, W, H, 0, px, sizeof px); add_hash(px, W * H); }
    FNA3D_DestroyDevice(dev);
    printf("stream %s: %016llx\n", argv[2], (unsigned long long)hash);
    return 0;
}
