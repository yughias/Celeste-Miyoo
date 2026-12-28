/* Shaded triangles and small sprites (scaled, turned, tinted) look the same from a converted file, which has faster ways, as
 * from plain pixels; and short rows blend like single pixels. Usage: strip_test file.mtx */
#include "../runtime/raster.c"
#include <stdio.h>
#include <time.h>

static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static float between(float a, float b) { return a + (b - a) * (float)(rand() / (double)RAND_MAX); }
static uint32_t colour(void) { uint32_t a = rand() & 255; return a << 24 | rand() % (a + 1) << 16 | rand() % (a + 1) << 8 | rand() % (a + 1); }

int main(int argc, char **argv) {
    enum { W = 320, H = 180 };
    if (argc != 2 || !raster_init((size_t)64 * N * 4)) return 2;
    texture *file = texture_map(argv[1]), *plain, *a = texture_new(W, H, 1), *b = texture_new(W, H, 1);
    if (!file) return 2;
    plain = texture_new(file->w, file->h, file->scale);
    texture_own(plain, 0); texture_own(a, 0); texture_own(b, 0);
    for (int y = 0; y < file->sh; y++) for (int x = 0; x < file->sw; x++) plain->px[y * file->sw + x] = texture_get(file, x, y);
    draw_state s = {.target = a, .cx1 = W, .cy1 = H, .src = 0, .dst = 5, .asrc = 0, .adst = 5, .mask = ~0u};
    raster_prepare(&s);

    long pixels = 0, off = 0;
    for (int round = 0; round < 4000; round++) {
        if (round % 50 == 0) for (int i = 0; i < W * H; i++) a->px[i] = b->px[i] = colour();
        s.wrap_u = rand() & 1; s.wrap_v = rand() & 1;
        s.cy0 = rand() % 3 ? 0 : 90;
        s.cx0 = rand() % 4 ? 0 : rand() % W;
        int narrow = rand() & 1;
        float x = between(-20, W + 20), u = between(-3, 3);
        vertex v[3];
        for (int i = 0; i < 3; i++)
            v[i] = (vertex){.x = narrow ? x + between(0, 12) : between(-60, W + 60), .y = between(-60, H + 60), .u = narrow ? u + between(0, 0.05f) : between(-3, 3), .v = between(-1, 2), .color = colour()};
        if (rand() % 8 == 0) v[1].y = v[0].y;
        int corners = 3;
        vertex q[4];
        memcpy(q, v, sizeof v);
        if (round & 1) { /* a sprite */
            static const uint32_t tints[] = {~0u, 0xff000000u, 0x80000000u, 0x60606060u, 0xff3080ffu, 0x80102040u};
            static const float sizes[] = {1, 1, 0.5f, 0.6667f, 2, 1.37f};
            int w = 1 + rand() % 60, h = 1 + rand() % 60, tu = rand() % file->sw - 4, tv = rand() % file->sh - 4, turn = rand() % 5, mirror = rand() & 1;
            float k = sizes[rand() % 6], px = between(-20, W), py = between(-20, H), angle = turn < 4 ? 0 : between(0, 6);
            if (k == 1) { px = floorf(px); py = floorf(py); }
            uint32_t tint = tints[rand() % 6];
            corners = 4;
            for (int i = 0; i < 4; i++) {
                int right = i == 1 || i == 2, below = i > 1, r = turn < 4 ? turn : 0;
                float x = right * w * k, y = below * h * k, c = cosf(angle), e = sinf(angle);
                float tx = r == 0 ? x : r == 1 ? h * k - y : r == 2 ? w * k - x : y, ty = r == 0 ? y : r == 1 ? x : r == 2 ? h * k - y : w * k - x;
                q[i] = (vertex){.x = px + tx * c - ty * e, .y = py + tx * e + ty * c, .u = (tu + (right ^ mirror) * w) / (float)file->sw, .v = (tv + below * h) / (float)file->sh, .color = tint};
            }
        }
        s.tex = file; s.target = a; raster_poly(&s, q, corners);
        s.tex = plain; s.target = b; raster_poly(&s, q, corners);
        for (int i = 0; i < W * H; i++) {
            pixels++;
            if (a->px[i] == b->px[i]) continue;
            int far = 0;
            for (int c = 0; c < 32; c += 8) { int e = (int)(a->px[i] >> c & 255) - (int)(b->px[i] >> c & 255); if (e < 0) e = -e; if (e > far) far = e; }
            off += far > 2; /* rounding may choose the texel next to it, here and there */
            a->px[i] = b->px[i];
        }
    }
    /* one sprite in the outline colour is the same as four black ones around it */
    for (int round = 0; round < 6000; round++) {
        if (round % 50 == 0) for (int i = 0; i < W * H; i++) a->px[i] = b->px[i] = colour();
        s.cx0 = rand() % 3 ? 0 : rand() % W; s.cx1 = rand() % 3 ? W : rand() % W;
        s.cy0 = rand() % 3 ? 0 : 90; s.cy1 = rand() % 3 ? H : 90;
        s.tex = file;
        int w = 1 + rand() % 30, h = 1 + rand() % 30, cut = round % 4, u = cut ? 128 + rand() % 34 : rand() % (file->sw - w), t = cut ? file->sh / 64 * 64 - 64 + rand() % 34 : rand() % (file->sh - h), turn = rand() % 5;
        float x = rand() % (W + 60) - 30 + (rand() & 1) * 0.5f, y = rand() % (H + 60) - 30 + (rand() & 1) * 0.5f, angle = turn < 4 ? turn * 1.570796f : between(0, 6), c = cosf(angle), e = sinf(angle);
        vertex q[4];
        for (int i = 0; i < 4; i++) {
            int right = i == 1 || i == 2, below = i > 1;
            float px = right * w - w * 0.5f, py = below * h - h * 0.5f;
            q[i] = (vertex){.x = x + px * c - py * e, .y = y + px * e + py * c, .u = (u + right * w) / (float)file->sw, .v = (t + below * h) / (float)file->sh, .color = RASTER_OUTLINE};
        }
        s.target = a; raster_poly(&s, q, 4);
        s.target = b;
        for (int k = 0; k < 4; k++) {
            vertex o[4];
            for (int i = 0; i < 4; i++) { o[i] = q[i]; o[i].x += k == 2 ? -1 : k == 3; o[i].y += k == 0 ? -1 : k == 1; o[i].color = 0xff000000u; }
            raster_poly(&s, o, 4);
        }
        for (int i = 0; i < W * H; i++) {
            pixels++;
            if (a->px[i] == b->px[i]) continue;
            off++;
            a->px[i] = b->px[i];
        }
    }
    printf("outlines agree, %ld pixels differ so far\n", off);
    s.cx0 = s.cy0 = 0; s.cx1 = W; s.cy1 = H;
    for (int round = 0; round < 20000; round++) {
        uint32_t from[24], to[24], want[24];
        int n = 1 + rand() % 24;
        for (int i = 0; i < n; i++) { from[i] = rand() % 3 ? colour() : rand() & 1 ? 0 : ~0u; to[i] = colour(); }
        uint32_t tint = round % 3 ? ~0u : round & 1 ? 0xff000000u : colour();
        for (int i = 0; i < n; i++) {
            uint32_t c = 0;
            for (int k = 0; k < 32; k += 8) c |= mul8(from[i] >> k & 255, tint >> k & 255) << k;
            want[i] = blend_px(&s, c, to[i]);
        }
        if (round & 1) compose_tinted(&s, to, from, n, tint);
        else { uint32_t copy[24]; memcpy(copy, from, sizeof copy); tint_row(copy, n, tint); compose(&s, 2, to, copy, n); }
        if (memcmp(to, want, (size_t)n * 4)) { printf("FAIL: a row of %d pixels is blended wrong\n", n); return 1; }
    }
    if (off * 20000 > pixels) { printf("FAIL: %ld of %ld pixels differ\n", off, pixels); return 1; }

    /* a curtain of light: strips four pixels wide */
    double took[2];
    s.wrap_u = s.wrap_v = 1; s.cx0 = s.cy0 = 0;
    for (int way = 0; way < 2; way++) {
        s.tex = way ? file : plain; s.target = a;
        double start = ms();
        for (int f = 0; f < 60; f++)
            for (int i = 0; i < 240; i++) {
                float x = i % 80 * 4, u = i * 0.02f, y = 40 + i % 7 + i / 80 * 20;
                vertex q[4] = {{x, y, u, 0.05f, 0x40201008, 0, 1}, {x + 4, y + 2, u + 0.02f, 0.05f, 0x30101010, 0, 1}, {x + 4, y + 82, u + 0.02f, 1, 0x80402010, 0, 1}, {x, y + 80, u, 1, 0x60303030, 0, 1}};
                vertex q2[3] = {q[0], q[2], q[3]};
                raster_poly(&s, q, 3);
                raster_poly(&s, q2, 3);
            }
        took[way] = (ms() - start) / 60;
    }
    /* crystals: small pieces, straight and turned, mostly as black outlines; then text */
    double small[4][2];
    for (int kind = 0; kind < 4; kind++) for (int way = 0; way < 2; way++) {
        s.tex = way ? file : plain;
        double start = ms();
        for (int f = 0; f < 60; f++)
            for (int i = 0; i < 1000; i++) {
                float x = i * 37 % 300, y = i * 13 % 160, z = kind == 2 ? 14 * 0.6f : 14, u = (128 + i % 80) / 256.f, w = (i % 100) / 128.f, u1 = u + 14 / 256.f, w1 = w + 14 / 128.f;
                uint32_t c = kind == 3 ? 0xff55357bu : kind == 2 || i % 5 == 0 ? ~0u : 0xff000000u;
                vertex q[4] = {{x, y, u, w, c, 0, 1}, {x + z, y, u1, w, c, 0, 1}, {x + z, y + z, u1, w1, c, 0, 1}, {x, y + z, u, w1, c, 0, 1}};
                if (kind == 1 || kind == 3) { vertex o = q[0]; for (int k = 0; k < 3; k++) { q[k].x = q[k + 1].x; q[k].y = q[k + 1].y; } q[3].x = o.x; q[3].y = o.y; }
                raster_poly(&s, q, 4);
            }
        small[kind][way] = (ms() - start) / 60;
    }
    for (int k = 0; k < 4; k++) printf("a thousand %s pieces: %.2f ms from plain pixels, %.2f ms from the file\n", k == 0 ? "straight" : k == 1 ? "turned" : k == 2 ? "scaled" : "coloured", small[k][0], small[k][1]);
    printf("shaded triangles agree (%ld of %ld pixels differ); a curtain of light: %.2f ms from plain pixels, %.2f ms from the file\n", off, pixels, took[0], took[1]);
    return 0;
}
