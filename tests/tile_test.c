/* The tile cache: every kind of tile is read right, and a frame that needs a few more tiles than fit loads only a few again.
 * Usage: tile_test file.mtx... */
#include "../runtime/raster.c"
#include <stdio.h>
#include <time.h>

/* One pixel, the plain way */
static uint32_t pixel(const texture *t, int i, int k) {
    const uint8_t *e = t->map + HEAD + i * 8, *b = t->map + rd32(e);
    switch (rd32(e + 4)) {
    case 0: return 0;
    case 1: return swap_rb(rd32(b));
    case 2: return swap_rb(rd32(b + (b[64 + k / 2] >> k % 2 * 4 & 15) * 4));
    case 3: return swap_rb(rd32(b + b[1024 + k] * 4));
    default: return swap_rb(rd32(b + k * 4));
    }
}
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(int argc, char **argv) {
    enum { ROOM = 256 };
    int bad = 0, seen[7] = {0};
    if (!raster_init((size_t)ROOM * N * 4)) return 2;
    for (int f = 1; f < argc; f++) {
        texture *t = texture_map(argv[f]);
        if (!t) { printf("cannot read %s\n", argv[f]); return 1; }
        for (int i = 0; i < t->tiles; i++) {
            uint32_t kind = rd32(t->map + HEAD + i * 8 + 4);
            const uint32_t *p = get_tile(t, i, 0);
            if (!p) { bad += kind != 0; continue; }
            seen[kind]++;
            const mark_t *m = &C[0].marks[(p - C[0].pool) / N];
            for (int y = 0; y < T; y++)
                for (int x = 0; x < T; x += 8) {
                    uint32_t any = 0, all = ~0u;
                    for (int k = 0; k < 8; k++) {
                        uint32_t c = p[y * T + x + k];
                        if (kind < 5) bad += c != pixel(t, i, y * T + x + k);
                        any |= c;
                        all &= c;
                    }
                    bad += (m->empty[y] >> x / 8 & 1) != !any || (m->opaque[y] >> x / 8 & 1) != (all >> 24 == 255);
                }
        }
        if (bad) { printf("%s: %d wrong pixels or marks\n", argv[f], bad); return 1; }
        texture_free(t);
    }
    printf("tiles read: %d plain, %d with 16 colours, %d with 256, %d full, %d + %d with 65536\n", seen[1], seen[2], seen[3], seen[4], seen[5], seen[6]);
    /* frames that go over the same tiles, some of them again and again as sprites do */
    texture *t = argc > 1 ? texture_map(argv[1]) : NULL;
    int list[600], n = 0;
    for (int i = 0; t && i < t->tiles && n < 600; i++) if (rd32(t->map + HEAD + i * 8 + 4)) list[n++] = i;
    if (n == 600) for (int need = 200; need <= 400; need += 50) {
        unsigned loads = 0;
        double start = 0;
        for (int k = 0; k < 60; k++) {
            if (k == 10) { loads = raster_tile_loads; start = ms(); }
            raster_next_frame();
            for (int i = 0; i < need; i++) { get_tile(t, list[i], 0); if (i % 4 == 0) get_tile(t, list[i / 40 * 8 % need], 0); }
        }
        double each = (raster_tile_loads - loads) / 50.0, most = need <= ROOM ? 0 : (need - ROOM) * 1.6 + RECENT;
        printf("a frame that needs %d tiles, with room for %d, loads %.1f: %.2f ms\n", need, ROOM, each, (ms() - start) / 50);
        if (each > most) { printf("FAIL: more than %.0f\n", most); bad++; }
    }
    return bad != 0;
}
