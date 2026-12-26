/* Convert run-length encoded .data textures to 64x64 tiles that can be paged in one by one.
 *
 * IN.data may also be a PNG unpacked by convert_textures.py.
 * Usage: texconv IN.data OUT.mtx [SCALE [RECTS]]
 *   SCALE  1 keeps every pixel (lossless). 2 to 8 stores a reduced image; coordinates stay the original ones.
 *   RECTS  text file: the new width and height, then one "x y w h new-x new-y" per sprite. Sprites move to places
 *          that start on a stored pixel and have empty space around them, so that neighbours never blend together.
 * Prints: width height tile-bytes empty solid pal4 pal8 raw rgb565 rgb565a8
 *
 * MTX2 layout, little endian:
 *   "MTX2", u32 original width, u32 original height, u32 scale, u32 tile count
 *   per tile: u32 offset, u32 kind        (tiles cover the stored image, ceil(size / scale))
 *   kinds: 0 empty, 1 solid (4 bytes), 2 pal4 (16 colours + 2048), 3 pal8 (256 colours + 4096),
 *          4 raw ARGB, 5 RGB565, 6 RGB565 + 8-bit alpha plane
 * Every tile is decoded again and compared: exact for scale 1, within MAX_ERROR per channel otherwise.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { T = 64, N = T * T, KINDS = 7, MAX_ERROR = 6 };
static const uint32_t kind_size[KINDS] = {0, 4, 16 * 4 + N / 2, 256 * 4 + N, N * 4, N * 2, N * 3};

static void die(const char *m, const char *f) { fprintf(stderr, "%s: %s\n", f, m); exit(1); }

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static uint8_t *slurp(const char *name, size_t *len) {
    FILE *f = fopen(name, "rb");
    if (!f) die("cannot open", name);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *b = malloc(n > 0 ? n : 1);
    if (!b || fread(b, 1, n, f) != (size_t)n) die("cannot read", name);
    fclose(f);
    *len = n;
    return b;
}

/* "PNGR", u32 width, height and PNG colour type, 256 RGBA palette entries, then the rows as PNG filters them */
static uint32_t *decode_png(const uint8_t *b, size_t len, uint32_t *w, uint32_t *h, const char *name) {
    static const int channels[7] = {1, 0, 3, 1, 2, 0, 4};
    if (len < 16 + 1024) die("too short", name);
    *w = rd32(b + 4); *h = rd32(b + 8);
    uint32_t type = rd32(b + 12);
    int n = type < 7 ? channels[type] : 0;
    if (!*w || !*h || *w > 8192 || *h > 8192 || !n) die("unexpected size or type", name);
    const uint8_t *palette = b + 16, *in = b + 16 + 1024;
    size_t stride = (size_t)*w * n;
    if (len - 16 - 1024 != (stride + 1) * *h) die("truncated", name);
    uint8_t *row = malloc(stride), *prev = calloc(1, stride);
    uint32_t *px = malloc((size_t)*w * *h * 4);
    if (!row || !prev || !px) die("out of memory", name);
    for (uint32_t y = 0; y < *h; y++, in += stride + 1) {
        for (size_t i = 0; i < stride; i++) {
            int left = i >= (size_t)n ? row[i - n] : 0, up = prev[i], corner = i >= (size_t)n ? prev[i - n] : 0, p = 0;
            switch (in[0]) {
            case 0: break;
            case 1: p = left; break;
            case 2: p = up; break;
            case 3: p = (left + up) >> 1; break;
            case 4: {
                int a = abs(up - corner), c = abs(left - corner), d = abs(left + up - 2 * corner);
                p = a <= c && a <= d ? left : c <= d ? up : corner;
                break;
            }
            default: die("bad PNG filter", name);
            }
            row[i] = (uint8_t)(in[1 + i] + p);
        }
        for (uint32_t x = 0; x < *w; x++) {
            const uint8_t *s = row + (size_t)x * n, *c = type == 3 ? palette + s[0] * 4 : s;
            int grey = type == 0 || type == 4;
            uint32_t a = type == 3 || type == 6 ? c[3] : type == 4 ? s[1] : 255, out = a << 24;
            for (int k = 0; k < 3; k++) out |= (c[grey ? 0 : k] * a + 127) / 255 << (16 - k * 8); /* premultiplied ARGB */
            px[(size_t)y * *w + x] = a ? out : 0;
        }
        uint8_t *t = prev; prev = row; row = t;
    }
    free(row);
    free(prev);
    return px;
}

static uint32_t *decode(const uint8_t *b, size_t len, uint32_t *w, uint32_t *h, const char *name) {
    if (len >= 4 && !memcmp(b, "PNGR", 4)) return decode_png(b, len, w, h, name);
    if (len < 9) die("too short", name);
    *w = rd32(b); *h = rd32(b + 4);
    int alpha = b[8];
    if (!*w || !*h || *w > 8192 || *h > 8192) die("unexpected size", name);
    size_t total = (size_t)*w * *h, o = 0, p = 9;
    uint32_t *px = malloc(total * 4);
    if (!px) die("out of memory", name);
    while (o < total) {
        if (p >= len) die("truncated", name);
        size_t run = b[p++];
        uint32_t a = 255, c = 0;
        if (alpha) { if (p >= len) die("truncated", name); a = b[p++]; }
        if (a) {
            if (p + 3 > len) die("truncated", name);
            c = a << 24 | (uint32_t)b[p + 2] << 16 | (uint32_t)b[p + 1] << 8 | b[p]; /* stored as B, G, R */
            p += 3;
        }
        if (!run || run > total - o) die("bad run length", name);
        while (run--) px[o++] = c;
    }
    if (p != len) die("unexpected trailing data", name);
    return px;
}

static int encode16(const uint32_t *t, uint8_t *out) {
    uint16_t *c = (uint16_t *)out;
    int opaque = 1;
    for (int i = 0; i < N; i++) {
        uint32_t a = t[i] >> 24, r = t[i] >> 16 & 255, g = t[i] >> 8 & 255, b = t[i] & 255;
        if (r > a || g > a || b > a) { memcpy(out, t, N * 4); return 4; }
        opaque &= a == 255;
        c[i] = (r * 31 + 127) / 255 << 11 | (g * 63 + 127) / 255 << 5 | (b * 31 + 127) / 255;
        out[N * 2 + i] = a;
    }
    return opaque ? 5 : 6;
}

/* Returns the tile kind and fills out[]. */
static int encode(const uint32_t *t, uint8_t *out, int lossy) {
    uint32_t pal[256] = {0};
    uint8_t idx[N];
    int n = 0, last = 0;
    for (int i = 0; i < N; i++) {
        if (n && pal[last] == t[i]) { idx[i] = last; continue; }
        int k = 0;
        while (k < n && pal[k] != t[i]) k++;
        if (k == n) {
            if (n == 256) { if (lossy) return encode16(t, out); memcpy(out, t, N * 4); return 4; }
            pal[n++] = t[i];
        }
        idx[i] = last = k;
    }
    if (n == 1) { memcpy(out, pal, 4); return pal[0] ? 1 : 0; }
    if (n <= 16) {
        memcpy(out, pal, 64);
        for (int i = 0; i < N; i += 2) out[64 + i / 2] = idx[i] | idx[i + 1] << 4;
        return 2;
    }
    memcpy(out, pal, 1024);
    memcpy(out + 1024, idx, N);
    return 3;
}

static uint32_t sample(int kind, const uint8_t *b, int i) {
    const uint32_t *c = (const uint32_t *)b;
    switch (kind) {
    case 0: return 0;
    case 1: return c[0];
    case 2: return c[b[64 + i / 2] >> (i & 1) * 4 & 15];
    case 3: return c[b[1024 + i]];
    case 4: return c[i];
    default: {
        uint32_t v = ((const uint16_t *)b)[i], a = kind == 6 ? b[N * 2 + i] : 255;
        uint32_t ch[3] = {v & 31, v >> 5 & 63, v >> 11}, px = a << 24;
        ch[0] = ch[0] << 3 | ch[0] >> 2;
        ch[1] = ch[1] << 2 | ch[1] >> 4;
        ch[2] = ch[2] << 3 | ch[2] >> 2;
        for (int k = 0; k < 3; k++) px |= (ch[k] > a ? a : ch[k]) << k * 8;
        return px;
    }
    }
}

static int close_enough(uint32_t a, uint32_t b, int limit) {
    for (int k = 0; k < 32; k += 8)
        if (abs((int)(a >> k & 255) - (int)(b >> k & 255)) > limit) return 0;
    return 1;
}

/* Builds the new sheet with every sprite in its new place */
static uint32_t *rearrange(uint32_t *px, uint32_t *w, uint32_t *h, uint32_t s, const char *rects) {
    FILE *f = fopen(rects, "r");
    uint32_t nw, nh, x, y, rw, rh, nx, ny, n = 0;
    if (!f || fscanf(f, "%u %u", &nw, &nh) != 2 || !nw || !nh || nw > 8192 || nh > 8192) die("bad new size", rects);
    uint32_t *out = calloc((size_t)nw * nh, 4);
    if (!out) die("out of memory", rects);
    while (fscanf(f, "%u %u %u %u %u %u", &x, &y, &rw, &rh, &nx, &ny) == 6) {
        if (x > *w || y > *h || rw > *w - x || rh > *h - y || nx > nw || ny > nh || rw > nw - nx || rh > nh - ny) die("rectangle outside texture", rects);
        if (nx % s || ny % s) die("a sprite does not start on a stored pixel", rects);
        for (uint32_t j = 0; j < rh; j++) memcpy(out + (size_t)(ny + j) * nw + nx, px + (size_t)(y + j) * *w + x, rw * 4);
        n++;
    }
    if (!feof(f) || !n) die("bad rectangle list", rects);
    fclose(f);
    free(px);
    *w = nw;
    *h = nh;
    return out;
}

/* Box filter */
static uint32_t *reduce(const uint32_t *px, uint32_t w, uint32_t h, uint32_t s) {
    uint32_t sw = (w + s - 1) / s, sh = (h + s - 1) / s;
    uint32_t *out = malloc((size_t)sw * sh * 4);
    if (!out) die("out of memory", "reduce");
    for (uint32_t by = 0; by < sh; by++)
        for (uint32_t bx = 0; bx < sw; bx++) {
            uint32_t n = 0, sum[4] = {0}, v = 0;
            for (uint32_t y = by * s; y < by * s + s && y < h; y++)
                for (uint32_t x = bx * s; x < bx * s + s && x < w; x++, n++)
                    for (int k = 0; k < 4; k++) sum[k] += px[(size_t)y * w + x] >> k * 8 & 255;
            for (int k = 0; k < 4; k++) v |= (sum[k] + n / 2) / n << k * 8;
            out[(size_t)by * sw + bx] = v;
        }
    return out;
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 5) { fputs("usage: texconv IN.data OUT.mtx [SCALE [RECTS]]\n", stderr); return 2; }
    uint32_t w, h, count[KINDS] = {0}, scale = argc > 3 ? strtoul(argv[3], NULL, 10) : 1;
    if (scale < 1 || scale > 8) die("scale must be 1 to 8", argv[3]);
    size_t len;
    uint8_t *file = slurp(argv[1], &len);
    uint32_t *px = decode(file, len, &w, &h, argv[1]);
    if (argc > 4) px = rearrange(px, &w, &h, scale, argv[4]);
    if (scale > 1) px = reduce(px, w, h, scale);
    uint32_t sw = (w + scale - 1) / scale, sh = (h + scale - 1) / scale;
    uint32_t tw = (sw + T - 1) / T, th = (sh + T - 1) / T, tiles = tw * th;
    uint32_t *index = malloc((size_t)tiles * 8), off = 20 + tiles * 8, body = 0;
    FILE *f = fopen(argv[2], "wb");
    if (!f || !index) die("cannot write", argv[2]);
    fseek(f, off, SEEK_SET);
    for (uint32_t i = 0; i < tiles; i++) {
        uint32_t t[N], enc[N], x0 = i % tw * T, y0 = i / tw * T;
        for (uint32_t y = 0; y < T; y++)
            for (uint32_t x = 0; x < T; x++)
                t[y * T + x] = x0 + x < sw && y0 + y < sh ? px[(size_t)(y0 + y) * sw + x0 + x] : 0;
        int k = encode(t, (uint8_t *)enc, scale > 1), limit = k >= 5 ? MAX_ERROR : 0;
        for (int j = 0; j < N; j++)
            if (!close_enough(sample(k, (uint8_t *)enc, j), t[j], limit)) die("verification failed", argv[1]);
        if (fwrite(enc, 1, kind_size[k], f) != kind_size[k]) die("cannot write", argv[2]);
        index[i * 2] = off + body;
        index[i * 2 + 1] = k;
        body += kind_size[k];
        count[k]++;
    }
    uint32_t head[4] = {w, h, scale, tiles};
    rewind(f);
    fwrite("MTX2", 1, 4, f);
    fwrite(head, 4, 4, f);
    fwrite(index, 8, tiles, f);
    if (ferror(f) || fclose(f)) die("cannot write", argv[2]);
    printf("%u %u %u", w, h, body);
    for (int k = 0; k < KINDS; k++) printf(" %u", count[k]);
    putchar('\n');
    return 0;
}
