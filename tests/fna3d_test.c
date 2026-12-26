/* Drives libFNA3D through its public interface, as FNA does.
 * Usage: fna3d_test pattern.ref pattern.raw W H [effect.xnb...]   Env: SHEET=ref file, SHOT=out.ppm */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define F(r, n, ...) extern r FNA3D_##n(__VA_ARGS__)
typedef void *P;
F(P, CreateDevice, P, uint8_t); F(void, DestroyDevice, P); F(void, SwapBuffers, P, P, P, P);
F(P, CreateTexture2D, P, int, int, int, int, uint8_t); F(void, SetTextureData2D, P, P, int, int, int, int, int, P, int);
F(void, GetTextureData2D, P, P, int, int, int, int, int, P, int); F(void, AddDisposeTexture, P, P);
F(P, Image_Load, P, P, P, P, int *, int *, int *, int, int, uint8_t); F(void, Image_Free, P);
F(void, CreateEffect, P, P, uint32_t, P *, P *); F(void, CloneEffect, P, P, P *, P *); F(void, AddDisposeEffect, P, P);
F(void, ApplyEffect, P, P, uint32_t, P); F(P, GenVertexBuffer, P, uint8_t, int, int); F(P, GenIndexBuffer, P, uint8_t, int, int);
F(void, SetVertexBufferData, P, P, int, P, int, int, int, int); F(void, SetIndexBufferData, P, P, int, P, int, int);
F(void, ApplyVertexBufferBindings, P, P, int, uint8_t, int); F(void, VerifySampler, P, int, P, P); F(void, SetBlendState, P, P);
F(void, DrawIndexedPrimitives, P, int, int, int, int, int, int, P, int); F(void, Clear, P, int, P, float, int);
F(P, GenDepthStencilRenderbuffer, P, int, int, int, int); F(void, SetDepthStencilState, P, P);
F(void, SetRenderTargets, P, P, int, P, int, uint8_t); F(void, SetViewport, P, P);

typedef struct { float x, y, z; uint32_t c; float u, v; } vtx;
typedef struct { char *name, *sem; int cls, type; unsigned rows, cols, elements, members; P member; unsigned count; float *values; unsigned na; P an; } param;
typedef struct { char *name; unsigned ns; P s; unsigned na; P an; } pass;
typedef struct { char *name; unsigned np; pass *p; unsigned na; P an; } tech;
typedef struct { int ne; P e; int np; param *p; int nt; tech *t; int no; P o; } fx;

static int32_t rd(P f, char *b, int32_t n) { return (int32_t)fread(b, 1, n, f); }
static void *slurp(const char *n, size_t *len) {
    FILE *f = fopen(n, "rb");
    if (!f) { printf("cannot open %s\n", n); exit(1); }
    fseek(f, 0, SEEK_END); *len = ftell(f); rewind(f);
    void *b = malloc(*len + 1);
    if (fread(b, 1, *len, f) != *len) exit(1);
    fclose(f);
    return b;
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)

static unsigned seed = 7;
static int R(int n) { seed = seed * 1664525u + 1013904223u; return (int)(seed >> 8) % n; }

static P dev, vb, ib;
static P load(const char *ref, int *w, int *h) {
    FILE *f = fopen(ref, "rb");
    int len;
    P im = f ? FNA3D_Image_Load(rd, NULL, NULL, f, w, h, &len, -1, -1, 0) : NULL;
    if (!im) return NULL;
    fclose(f);
    P t = FNA3D_CreateTexture2D(dev, 0, *w, *h, 1, 0);
    FNA3D_SetTextureData2D(dev, t, 0, 0, *w, *h, 0, im, len);
    FNA3D_Image_Free(im);
    return t;
}
static void quads(vtx *v, int n) {
    int32_t el[] = {0, 2, 0, 0, 12, 4, 1, 0, 16, 1, 2, 0};
    struct { P vb; int32_t stride, n; P el; int32_t off, freq; } bind = {vb, 24, 3, el, 0, 0};
    FNA3D_SetVertexBufferData(dev, vb, 0, v, n * 4, 24, 24, 0);
    FNA3D_ApplyVertexBufferBindings(dev, &bind, 1, 1, 0);
    FNA3D_DrawIndexedPrimitives(dev, 0, 0, 0, n * 4, 0, n * 2, ib, 0);
}
static P timed;
static void settle(void) { uint32_t c; FNA3D_GetTextureData2D(dev, timed, 0, 0, 1, 1, 0, &c, 4); } /* wait until drawn */
static void quad(vtx *v, float x, float y, float w, float h, float u0, float v0, float u1, float v1, uint32_t c) {
    v[0] = (vtx){x, y, 0, c, u0, v0}; v[1] = (vtx){x + w, y, 0, c, u1, v0};
    v[2] = (vtx){x, y + h, 0, c, u0, v1}; v[3] = (vtx){x + w, y + h, 0, c, u1, v1};
}
static void bind_tex(P t, int wrap) { int32_t s[7] = {1, wrap ? 0 : 1, wrap ? 0 : 1, 0, 0, 0, 0}; FNA3D_VerifySampler(dev, 0, t, s); }

int main(int argc, char **argv) {
    if (argc < 5) return 2;
    int W = atoi(argv[3]), H = atoi(argv[4]), w, h;
    size_t len;
    uint32_t *raw = slurp(argv[2], &len), changes[6];
    struct { int32_t w, h, f, s; P win; uint8_t fs; int32_t d, i, o, u; } pp = {320, 180, 0, 0, NULL, 0, 0, 0, 0, 0};
    dev = FNA3D_CreateDevice(&pp, 0);
    CHECK(dev, "device");

    P e = NULL, ed = NULL, sprite = NULL;
    fx *sd = NULL;
    for (int i = 5; i < argc; i++) {
        uint8_t *x = slurp(argv[i], &len), sig[4] = {0xcf, 0x0b, 0xf0, 0xbc};
        size_t o = 0;
        while (o + 8 < len && memcmp(x + o, sig, 4)) o++;
        uint32_t size;
        memcpy(&size, x + o - 4, 4);
        CHECK(size <= len - o, "effect size in %s", argv[i]);
        FNA3D_CreateEffect(dev, x + o, size, &e, &ed);
        fx *d = ed;
        printf("%s:", strrchr(argv[i], '/') + 1);
        for (int k = 0; k < d->np; k++) printf(" %s%s(%d,%ux%u)", d->p[k].name, d->p[k].type >= 5 ? "*" : "", d->p[k].type, d->p[k].rows, d->p[k].cols);
        printf(" |");
        for (int k = 0; k < d->nt; k++) printf(" %s/%u", d->t[k].name, d->t[k].np);
        puts("");
        P c, cd;
        FNA3D_CloneEffect(dev, e, &c, &cd);
        CHECK(((fx *)cd)->np == d->np, "clone");
        FNA3D_AddDisposeEffect(dev, c);
        if (!sprite)
            for (int k = 0; k < d->np; k++)
                if (d->p[k].type == 3 && d->p[k].rows == 4 && d->p[k].cols == 4) { sprite = e; sd = d; break; }
        free(x);
    }
    int32_t alpha[12] = {0, 5, 0, 0, 5, 0, 15, 15, 15, 15, -1, -1}, opaque[12] = {0, 1, 0, 0, 1, 0, 15, 15, 15, 15, -1, -1};
    if (sprite) {
        float m[16] = {2 / 320.f, 0, 0, -1, 0, -2 / 180.f, 0, 1, 0, 0, 1, 0, 0, 0, 0, 1};
        for (int k = 0; k < sd->np; k++) if (sd->p[k].type == 3 && sd->p[k].rows == 4 && sd->p[k].cols == 4) memcpy(sd->p[k].values, m, sizeof m);
        FNA3D_ApplyEffect(dev, sprite, 0, changes);
    }
    /* without an effect, positions are already in clip space */
#define PX(q) do { if (!sprite) for (int z_ = 0; z_ < 4; z_++) { (q)[z_].x = (q)[z_].x / 160 - 1; (q)[z_].y = 1 - (q)[z_].y / 90; } } while (0)
    vb = FNA3D_GenVertexBuffer(dev, 1, 0, 2048 * 4 * 24);
    ib = FNA3D_GenIndexBuffer(dev, 0, 0, 2048 * 12);
    uint16_t *ix = malloc(2048 * 12);
    for (int i = 0; i < 2048; i++) { uint16_t q[6] = {i * 4, i * 4 + 1, i * 4 + 2, i * 4 + 3, i * 4 + 2, i * 4 + 1}; memcpy(ix + i * 6, q, 12); }
    FNA3D_SetIndexBufferData(dev, ib, 0, ix, 2048 * 12, 0);

    P t = load(argv[1], &w, &h);
    CHECK(t && w == W && h == H, "converted texture did not load");
    uint32_t *back = malloc((size_t)W * H * 4), *out = malloc(320 * 180 * 4);
    FNA3D_GetTextureData2D(dev, t, 0, 0, W, H, 0, back, W * H * 4);
    CHECK(!memcmp(back, raw, (size_t)W * H * 4), "converted texture differs from its source");

    P rt = FNA3D_CreateTexture2D(dev, 0, 320, 180, 1, 1);
    struct { uint8_t type; int32_t a, b, l, m; P tex, col; } tb = {0, 0, 0, 1, 0, rt, NULL};
    struct { int32_t x, y, w, h; float a, b; } vp = {0, 0, 320, 180, 0, 1};
    float black[4] = {0, 0, 0, 1};
    FNA3D_SetRenderTargets(dev, &tb, 1, NULL, 0, 0);
    FNA3D_SetViewport(dev, &vp);
    vtx v[4];
    /* sprites: whole-pixel and fractional positions, flips, and whole-number zoom must be pixel exact */
    for (int k = 0; k < 3000; k++) {
        int sw = 1 + R(60), sh = 1 + R(60), sx = R(W - sw), sy = R(H - sh), z = 1 + R(3), fx_ = R(2), fy_ = R(2);
        float x = R(340) - 20 + R(4) * 0.25f, y = R(200) - 20 + R(4) * 0.25f;
        float u0 = (float)sx / W, u1 = (float)(sx + sw) / W, v0 = (float)sy / H, v1 = (float)(sy + sh) / H;
        FNA3D_Clear(dev, 1, black, 1, 0);
        FNA3D_SetBlendState(dev, opaque);
        bind_tex(t, 0);
        quad(v, x, y, sw * z, sh * z, fx_ ? u1 : u0, fy_ ? v1 : v0, fx_ ? u0 : u1, fy_ ? v0 : v1, 0xffffffffu);
        PX(v);
        quads(v, 1);
        FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
        for (int j = 0; j < 180; j++)
            for (int i = 0; i < 320; i++) {
                float a = i + 0.5f - x, b = j + 0.5f - y;
                uint32_t want = 0xff000000u;
                if (fmodf(x, 1) != 0.5f && fmodf(y, 1) != 0.5f && fmodf(x, 1) != -0.5f && fmodf(y, 1) != -0.5f) {
                    if (a >= 0 && b >= 0 && a < sw * z && b < sh * z) {
                        int c = (int)(a / z), r = (int)(b / z);
                        want = raw[(sy + (fy_ ? sh - 1 - r : r)) * W + sx + (fx_ ? sw - 1 - c : c)];
                    }
                    CHECK(out[j * 320 + i] == want, "sprite %d pixel %d,%d: %08x, expected %08x (zoom %d flip %d%d at %.2f,%.2f)", k, i, j, out[j * 320 + i], want, z, fx_, fy_, x, y);
                }
            }
    }
    /* blended sprites, plain and tinted, over a colour */
    for (int k = 0; k < 1500; k++) {
        int sw = 1 + R(120), sh = 1 + R(60), sx = R(W - sw), sy = R(H - sh), x = R(200), y = R(120);
        uint32_t tint = R(2) ? 0xffffffffu : (uint32_t)R(1 << 16) << 16 | (uint32_t)R(1 << 16);
        float back_[4] = {0.2f, 0.4f, 0.6f, 1};
        FNA3D_Clear(dev, 1, back_, 1, 0);
        FNA3D_SetBlendState(dev, alpha);
        bind_tex(t, 0);
        quad(v, x, y, sw, sh, (float)sx / W, (float)sy / H, (float)(sx + sw) / W, (float)(sy + sh) / H, tint);
        PX(v);
        quads(v, 1);
        FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
        for (int j = 0; j < 180; j++)
            for (int i = 0; i < 320; i++) {
                uint32_t want = 0xff996633u;
                if (i >= x && i < x + sw && j >= y && j < y + sh) {
                    uint32_t c = raw[(sy + j - y) * W + sx + i - x], o = 0;
#define M8(a, b) (((a) * (b) + (((a) * (b) + 128) >> 8) + 128) >> 8)
                    uint32_t a_ = M8(c >> 24, tint >> 24);
                    for (int q = 0; q < 32; q += 8) {
                        uint32_t r = M8(c >> q & 255, tint >> q & 255) + M8(want >> q & 255, 255 - a_);
                        o |= (r > 255 ? 255 : r) << q;
                    }
                    want = o;
                }
                CHECK(out[j * 320 + i] == want, "blended sprite %d pixel %d,%d: %08x, expected %08x", k, i, j, out[j * 320 + i], want);
            }
    }
    /* two triangles sharing an edge must cover each pixel once: additive white at 100/255 */
    FNA3D_Clear(dev, 1, black, 1, 0);
    int32_t add[12] = {0, 0, 0, 0, 0, 0, 15, 15, 15, 15, -1, -1};
    FNA3D_SetBlendState(dev, add);
    bind_tex(NULL, 0);
    quad(v, 20, 10, 200, 120, 0, 0, 1, 1, 0x00646464u);
    v[3].x += 37.3f; v[3].y += 11.7f; /* not a parallelogram, so it is drawn as two triangles */
    PX(v);
    quads(v, 1);
    FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
    int hit = 0;
    for (int i = 0; i < 320 * 180; i++) { CHECK(out[i] == 0xff000000u || out[i] == 0xff646464u, "seam pixel %08x", out[i]); hit += out[i] == 0xff646464u; }
    CHECK(hit > 24000, "triangles covered only %d pixels", hit);
    /* every blend factor and function, against a plain formula */
    for (int k = 0; k < 4000; k++) {
        int32_t bs[12] = {R(13), R(13), R(5), R(13), R(13), R(5), R(4) ? 15 : R(16), 15, 15, 15, (int32_t)((uint32_t)R(1 << 24) << 8 | (uint32_t)R(256)), -1};
        uint32_t s = (uint32_t)R(1 << 16) << 16 | (uint32_t)R(1 << 16), dd = (uint32_t)R(1 << 16) << 16 | (uint32_t)R(1 << 16), want = 0;
        float col[4];
        for (int i = 0; i < 4; i++) col[i] = (dd >> i * 8 & 255) / 255.f;
        FNA3D_Clear(dev, 1, col, 1, 0);
        FNA3D_SetBlendState(dev, bs);
        quad(v, 3, 3, 21, 2, 0, 0, 1, 1, s);
        PX(v);
        quads(v, 1);
        uint32_t got[21];
        FNA3D_GetTextureData2D(dev, rt, 3, 3, 21, 1, 0, got, sizeof got);
#define CH(c, i) ((int)((c) >> (i) * 8 & 255))
#define MU(a, b) (((a) * (b) + (((a) * (b) + 128) >> 8) + 128) >> 8)
        for (int i = 0; i < 4; i++) {
            int f[2], sa = CH(s, 3), da = CH(dd, 3), fn = bs[i == 3 ? 5 : 2], x;
            for (int j = 0; j < 2; j++) {
                int all[13] = {255, 0, CH(s, i), 255 - CH(s, i), sa, 255 - sa, CH(dd, i), 255 - CH(dd, i), da, 255 - da, CH((uint32_t)bs[10], i),
                               255 - CH((uint32_t)bs[10], i), i == 3 ? 255 : sa < 255 - da ? sa : 255 - da};
                f[j] = all[bs[(i == 3 ? 3 : 0) + j]];
            }
            int a = MU(CH(s, i), f[0]), b = MU(CH(dd, i), f[1]);
            x = fn == 0 ? a + b : fn == 1 ? a - b : fn == 2 ? b - a : fn == 3 ? (CH(s, i) > CH(dd, i) ? CH(s, i) : CH(dd, i)) : (CH(s, i) < CH(dd, i) ? CH(s, i) : CH(dd, i));
            x = x < 0 ? 0 : x > 255 ? 255 : x;
            want |= (uint32_t)(bs[6] >> i & 1 ? x : CH(dd, i)) << i * 8;
        }
        for (int i = 0; i < 21; i++) CHECK(got[i] == want, "blend %d/%d func %d, alpha %d/%d func %d, pixel %d: %08x expected %08x", bs[0], bs[1], bs[2], bs[3], bs[4], bs[5], i, got[i], want);
    }
    if (sprite) { /* a floor seen in perspective, reaching behind the camera, with something in front and behind */
        uint8_t ds[64] = {1, 1, 0, 0, 3};
        float saved[16], persp[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1.001f, -0.1f, 0, 0, 1, 0};
        P z = FNA3D_GenDepthStencilRenderbuffer(dev, 320, 180, 3, 0);
        FNA3D_SetRenderTargets(dev, &tb, 1, z, 3, 0);
        FNA3D_SetViewport(dev, &vp);
        for (int k = 0; k < sd->np; k++) if (sd->p[k].type == 3 && sd->p[k].rows == 4 && sd->p[k].cols == 4) { memcpy(saved, sd->p[k].values, 64); memcpy(sd->p[k].values, persp, 64); }
        FNA3D_ApplyEffect(dev, sprite, 0, changes);
        FNA3D_SetBlendState(dev, opaque);
        FNA3D_SetDepthStencilState(dev, ds);
        FNA3D_Clear(dev, 3, black, 1, 0);
        bind_tex(t, 1);
        vtx near_[4] = {{-1, 1, 2, 0xff0000ff, 0, 0}, {1, 1, 2, 0xff0000ff, 1, 0}, {-1, -1, 2, 0xff0000ff, 0, 1}, {1, -1, 2, 0xff0000ff, 1, 1}};
        vtx far_[4] = {{-8, 8, 4, 0xff00ff00, 0, 0}, {8, 8, 4, 0xff00ff00, 1, 0}, {-8, -8, 4, 0xff00ff00, 0, 1}, {8, -8, 4, 0xff00ff00, 1, 1}};
        vtx floor_[4] = {{-9, -1.5f, 9, 0xffff0000, 0, 0}, {9, -1.5f, 9, 0xffff0000, 1, 0}, {-9, -1.5f, -3, 0xffff0000, 0, 1}, {9, -1.5f, -3, 0xffff0000, 1, 1}};
        bind_tex(NULL, 0);
        quads(near_, 1);
        quads(far_, 1);
        quads(floor_, 1);
        FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
        CHECK(out[90 * 320 + 160] == 0xff0000ffu, "near surface hidden: %08x", out[90 * 320 + 160]);
        CHECK(out[10 * 320 + 160] == 0xff00ff00u, "far surface missing: %08x", out[10 * 320 + 160]);
        CHECK(out[175 * 320 + 160] == 0xffff0000u, "floor near the camera missing: %08x", out[175 * 320 + 160]);
        P stripes = getenv("STRIPES") ? load(getenv("STRIPES"), &w, &h) : NULL;
        for (int far = 0; stripes && far < 2; far++) { /* one-pixel stripes: exact when near, evenly mixed when far */
            float zz = far ? 20 : 0.6f, half = far ? 3 : 1;
            vtx wall[4] = {{-half, half, zz, ~0u, 0, 0}, {half, half, zz * 1.02f, ~0u, 1, 0}, {-half, -half, zz, ~0u, 0, 1}, {half, -half, zz * 1.02f, ~0u, 1, 1}};
            FNA3D_Clear(dev, 3, black, 1, 0);
            bind_tex(stripes, 0);
            quads(wall, 1);
            FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
            for (int side = 0; side < 2; side++)
                for (int x = 0; x < 8; x++) {
                    uint32_t got = out[86 * 320 + (side ? 166 : 146) + x], on = side ? 0xffffffffu : 0xff0000ffu, mix = side ? 0xff808080u : 0xff000080u;
                    CHECK(far ? got == mix : got == on || got == 0xff000000u, "stripes, far %d, side %d: %08x", far, side, got);
                }
        }
        ds[0] = 0;
        FNA3D_SetDepthStencilState(dev, ds);
        FNA3D_SetRenderTargets(dev, &tb, 1, NULL, 0, 0);
        FNA3D_SetViewport(dev, &vp);
        for (int k = 0; k < sd->np; k++) if (sd->p[k].type == 3 && sd->p[k].rows == 4 && sd->p[k].cols == 4) memcpy(sd->p[k].values, saved, 64);
        FNA3D_ApplyEffect(dev, sprite, 0, changes);
        puts("depth and clipping checks passed");
    }
    if (sprite) { /* repeating art, drawn unscaled from any starting point */
        for (int start = -700; start < 700; start += 137) {
            vtx v[4];
            quad(v, 0, 0, 320, 180, start / (float)W, 0, (start + 320) / (float)W, 180 / (float)H, ~0u);
            FNA3D_SetBlendState(dev, opaque);
            bind_tex(t, 1);
            quads(v, 1);
            FNA3D_GetTextureData2D(dev, rt, 0, 0, 320, 180, 0, out, 320 * 180 * 4);
            for (int i = 0; i < 320 * 180; i++) {
                uint32_t want = raw[i / 320 * W + ((i % 320 + start) % W + W) % W];
                CHECK(out[i] == want, "repeat from %d, pixel %d,%d: %08x expected %08x", start, i % 320, i / 320, out[i], want);
            }
        }
        FNA3D_Clear(dev, 1, black, 1, 0); /* leave a solid picture for the timings below */
        puts("repeating art checks passed");
    }
    /* a large render target is stored smaller but keeps its logical size */
    P big = FNA3D_CreateTexture2D(dev, 0, 1920, 1080, 1, 1);
    tb.tex = big;
    vp.w = 1920; vp.h = 1080;
    FNA3D_SetRenderTargets(dev, &tb, 1, NULL, 0, 0);
    FNA3D_SetViewport(dev, &vp);
    float red[4] = {1, 0, 0, 1};
    FNA3D_Clear(dev, 1, red, 1, 0);
    uint32_t px;
    FNA3D_GetTextureData2D(dev, big, 1919, 1079, 1, 1, 0, &px, 4);
    CHECK(px == 0xff0000ffu, "large target pixel %08x", px);
    vp.w = 320; vp.h = 180;
    FNA3D_SetRenderTargets(dev, NULL, 0, NULL, 0, 0);
    FNA3D_SetViewport(dev, &vp);
    puts("drawing checks passed");

    timed = rt;
    /* speed: 1000 sprites of 16x16 through the whole interface, plus one full-screen pass */
    vtx *many = malloc(1001 * 4 * sizeof *many);
    bind_tex(t, 0);
    FNA3D_SetBlendState(dev, alpha);
    for (int i = 0; i < 1000; i++) { quad(many + i * 4, i * 37 % 304, i * 53 % 164, 16, 16, (float)(i % 8 * 16) / W, 0, (float)(i % 8 * 16 + 16) / W, 16.f / H, 0xffffffffu); PX(many + i * 4); }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int f = 0; f < 60; f++) { FNA3D_Clear(dev, 1, black, 1, 0); quads(many, 1000); }
    settle();
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("1000 sprites: %.2f ms per frame\n", ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 60);
    quad(v, 0, 0, 320, 180, 0, 0, 1, 1, 0xffffffffu);
    PX(v);
    bind_tex(rt, 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int f = 0; f < 60; f++) quads(v, 1);
    settle();
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("full-screen layer: %.2f ms\n", ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 60);
#define TIME(label, prep) do { prep; clock_gettime(CLOCK_MONOTONIC, &a); for (int f = 0; f < 60; f++) quads(v, 1); settle(); clock_gettime(CLOCK_MONOTONIC, &b); \
        printf(label ": %.2f ms\n", ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 60); } while (0)
    int32_t mult[12] = {6, 1, 0, 6, 1, 0, 15, 15, 15, 15, -1, -1};
    TIME("full-screen multiply", FNA3D_SetBlendState(dev, mult));
    FNA3D_SetBlendState(dev, alpha);
    TIME("full-screen gradient", v[1].c = v[3].c = 0x80402010u);
    tb.tex = big; vp.w = 1920; vp.h = 1080;
    FNA3D_SetRenderTargets(dev, &tb, 1, NULL, 0, 0);
    FNA3D_SetViewport(dev, &vp);
    TIME("double-size copy to 640x360", v[1].c = v[3].c = 0xffffffffu; FNA3D_SetBlendState(dev, opaque));
    { /* what a level does at the end: the picture and the HUD layer over a target with depth */
        uint8_t ds[64] = {1, 1, 0, 0, 3};
        P z = FNA3D_GenDepthStencilRenderbuffer(dev, 1920, 1080, 3, 0), hud = FNA3D_CreateTexture2D(dev, 0, 1922, 1082, 1, 1);
        FNA3D_SetRenderTargets(dev, &tb, 1, z, 3, 0);
        FNA3D_SetViewport(dev, &vp);
        FNA3D_SetDepthStencilState(dev, ds);
        FNA3D_Clear(dev, 3, black, 1, 0);
        TIME("picture to screen buffer with depth", FNA3D_SetBlendState(dev, alpha));
        bind_tex(hud, 0);
        TIME("empty HUD with depth", (void)0);
        uint32_t dot = 0x80402010u;
        FNA3D_SetTextureData2D(dev, hud, 3, 3, 1, 1, 0, &dot, 4);
        TIME("used HUD with depth", (void)0);
        ds[0] = 0;
        FNA3D_SetDepthStencilState(dev, ds);
        /* like a level: 1400 sprites and 5 full layers from converted art, at 320x180 */
        tb.tex = rt; vp.w = 320; vp.h = 180;
        FNA3D_SetRenderTargets(dev, &tb, 1, NULL, 0, 0);
        FNA3D_SetViewport(dev, &vp);
        P sheet = getenv("SHEET") ? load(getenv("SHEET"), &w, &h) : NULL;
        for (int kind = 0; sheet && kind < 3; kind++) {
            static const char *const label[3] = {"1400 atlas sprites, 8 to 24 pixels", "1400 atlas sprites, 1 pixel", "5 atlas layers"};
            int n = kind == 2 ? 5 : 1400;
            bind_tex(sheet, 0);
            vtx *lv = malloc(n * 4 * sizeof *lv);
            seed = 5;
            for (int i = 0; i < n; i++) { /* from one part of the atlas, as a chapter does */
                int s = 8 + R(3) * 8, qw = kind == 2 ? 320 : kind ? 1 : s, qh = kind == 2 ? 180 : kind ? 1 : s, x = 1024 + R(700), y = 1024 + R(700);
                quad(lv + i * 4, kind == 2 ? 0 : R(320 - s), kind == 2 ? 0 : R(180 - s), qw, qh, (float)x / w, (float)y / h, (float)(x + qw) / w, (float)(y + qh) / h, 0xffffffffu);
                PX(lv + i * 4);
            }
            FNA3D_SetBlendState(dev, alpha);
            for (int warm = 0; warm < 2; warm++) {
                clock_gettime(CLOCK_MONOTONIC, &a);
                for (int f = 0; f < 60; f++) quads(lv, n);
                settle();
                clock_gettime(CLOCK_MONOTONIC, &b);
            }
            printf("%s: %.2f ms\n", label[kind], ((b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6) / 60);
            free(lv);
        }
    }
    FNA3D_SetRenderTargets(dev, NULL, 0, NULL, 0, 0);
    FNA3D_SwapBuffers(dev, NULL, NULL, NULL);
    FNA3D_AddDisposeTexture(dev, t); FNA3D_AddDisposeTexture(dev, rt); FNA3D_AddDisposeTexture(dev, big);
    FNA3D_DestroyDevice(dev);
    puts("all checks passed");
    return 0;
}
