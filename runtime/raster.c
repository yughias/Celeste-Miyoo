#include "raster.h"
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

enum { T = 64, N = T * T, HEAD = 20, RUN = 640 };
typedef struct { texture *t; int tile; unsigned used, partly; } slot_t; /* partly: 1 + the frame in which it was made without all of its pieces, or 0 */
typedef struct { uint8_t empty[T], opaque[T], half; } mark_t; /* per cached tile and row: one bit for every 8 pixels. half: has half-clear pixels */
static struct {
    slot_t *slots;
    uint32_t *pool;
    mark_t *marks;
    unsigned tick, frame, now, before; /* now, before: tick when this frame and the last began */
    int patience;             /* how many ms of a frame may be spent waiting for the card; after that, leave out what is not there. 0: no limit */
    unsigned absent;          /* how often something was left out */
    double waited;            /* for the card in this frame, in ms */
} C[CACHES];
static unsigned frame;
void raster_next_frame(void) { __atomic_fetch_add(&frame, 1, __ATOMIC_RELAXED); }
static int nslots;
unsigned raster_tile_loads, raster_tiles_used, raster_tiles_late, raster_tiles_absent;

int raster_init(size_t bytes) {
    if (C[0].pool) return 1;
    nslots = (int)(bytes / (N * 4));
    for (int i = 0; i < CACHES; i++) {
        C[i].slots = calloc(nslots, sizeof *C[i].slots);
        C[i].pool = malloc((size_t)nslots * N * 4);
        C[i].marks = malloc(nslots * sizeof *C[i].marks);
        if (nslots < 1 || !C[i].slots || !C[i].pool || !C[i].marks) return 0;
    }
    return 1;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
/* files hold 0xAARRGGBB */
static inline uint32_t swap_rb(uint32_t c) { return (c & 0xff00ff00u) | (c >> 16 & 255) | (c & 255) << 16; }

static void mark_tile(const uint32_t *p, mark_t *m);

/* One tile of a file, and which parts of it are clear or solid */
static void decode_tile(const texture *t, int i, uint32_t *out, mark_t *m) {
    const uint8_t *e = t->map + HEAD + i * 8, *b = t->map + rd32(e);
    uint32_t kind = rd32(e + 4), pal[256];
    if (kind == 1) {
        uint32_t c = swap_rb(rd32(b));
        for (int k = 0; k < N; k++) out[k] = c;
    } else if (kind == 2) {
        for (int k = 0; k < 16; k++) pal[k] = swap_rb(rd32(b + k * 4));
#ifdef __ARM_NEON
        uint8x16x4_t planes = vld4q_u8((const uint8_t *)pal);
        uint8x8x2_t look[4];
        for (int c = 0; c < 4; c++) look[c] = (uint8x8x2_t){{vget_low_u8(planes.val[c]), vget_high_u8(planes.val[c])}};
        const uint8_t *in = b + 64;
        m->half = 0;
        for (int k = 0; k < 16; k++) m->half |= pal[k] && pal[k] >> 24 != 255;
        for (int y = 0; y < T; y++) {
            int e = 0, o = 0;
            for (int x = 0; x < T / 16; x++, in += 8, out += 16) {
                uint8x8_t v = vld1_u8(in);
                uint8x8x2_t two = vzip_u8(vand_u8(v, vdup_n_u8(15)), vshr_n_u8(v, 4));
                for (int h = 0; h < 2; h++) {
                    uint8x8x4_t q;
                    for (int c = 0; c < 4; c++) q.val[c] = vtbl2_u8(look[c], two.val[h]);
                    vst4_u8((uint8_t *)(out + h * 8), q);
                    uint64_t any = vget_lane_u64(vreinterpret_u64_u8(vorr_u8(vorr_u8(q.val[0], q.val[1]), vorr_u8(q.val[2], q.val[3]))), 0);
                    uint64_t alpha = vget_lane_u64(vreinterpret_u64_u8(q.val[3]), 0);
                    e |= !any << (x * 2 + h);
                    o |= (alpha == ~0ull) << (x * 2 + h);
                }
            }
            m->empty[y] = e;
            m->opaque[y] = o;
        }
        return;
#else
        for (int k = 0; k < N / 2; k++) { out[k * 2] = pal[b[64 + k] & 15]; out[k * 2 + 1] = pal[b[64 + k] >> 4]; }
#endif
    } else if (kind == 3) {
        for (int k = 0; k < 256; k++) pal[k] = swap_rb(rd32(b + k * 4));
        const uint8_t *in = b + 1024;
        m->half = 0;
        for (int k = 0; k < 256; k++) m->half |= pal[k] && pal[k] >> 24 != 255;
        for (int y = 0; y < T; y++) {
            int e = 0, o = 0;
            for (int x = 0; x < 8; x++) {
                uint32_t any = 0, all = 0xffffffffu;
                for (int k = 0; k < 8; k++) { uint32_t c = *out++ = pal[*in++]; any |= c; all &= c; }
                e |= !any << x;
                o |= (all >> 24 == 255) << x;
            }
            m->empty[y] = e;
            m->opaque[y] = o;
        }
        return;
    } else if (kind == 4) {
        for (int k = 0; k < N; k++) out[k] = swap_rb(rd32(b + k * 4));
    } else
        for (int k = 0; k < N; k++) {
            uint32_t v = b[k * 2] | b[k * 2 + 1] << 8, a = kind == 6 ? b[N * 2 + k] : 255;
            uint32_t r = v >> 11, g = v >> 5 & 63, l = v & 31;
            r = r << 3 | r >> 2; g = g << 2 | g >> 4; l = l << 3 | l >> 2;
            out[k] = a << 24 | (l > a ? a : l) << 16 | (g > a ? a : g) << 8 | (r > a ? a : r);
        }
    mark_tile(out, m);
}

static void mark_tile(const uint32_t *p, mark_t *m) {
    m->half = 0;
    for (int k = 0; k < N; k++) m->half |= p[k] && p[k] >> 24 != 255;
    for (int y = 0; y < T; y++) {
        int e = 0, o = 0;
        for (int b = 0; b < 8; b++) {
            uint32_t any = 0, all = 0xffffffffu;
            for (int x = 0; x < 8; x++, p++) { any |= *p; all &= *p; }
            e |= !any << b;
            o |= (all >> 24 == 255) << b;
        }
        m->empty[y] = e;
        m->opaque[y] = o;
    }
}

/* ---- art that is still on the card ----
 * Files are mapped, so a tile that is not in memory would be read when it is drawn, and the game would stop until the card
 * answers: mostly for a few milliseconds, but now and then for a quarter of a second or more. A second thread reads such
 * tiles instead. Drawing waits for it a little and then goes on without them; they appear as soon as they are there. This
 * is only for pictures that are drawn again in every frame. All others wait as long as it takes. */
enum { ASKED = 64, PAGE = 4096, BLOCK = 32 << 10 };
static const uint32_t bytes_of[7] = {0, 4, 64 + N / 2, 1024 + N, N * 4, N * 2, N * 3}; /* a tile of each kind */
static struct {
    pthread_mutex_t m;
    pthread_cond_t ask, got;
    struct { texture *t; int tile; } list[ASKED];
    int n, on, quit;
    const texture *reading;
    pthread_t thread;
} A = {.m = PTHREAD_MUTEX_INITIALIZER, .ask = PTHREAD_COND_INITIALIZER};

static const uint8_t *tile_data(const texture *t, int i, size_t *len) {
    const uint8_t *e = t->map + HEAD + i * 8;
    *len = bytes_of[rd32(e + 4)];
    return t->map + rd32(e);
}
static int in_memory(const texture *t, int i) {
    unsigned char here[N * 4 / PAGE + 2];
    size_t len;
    const uint8_t *at = tile_data(t, i, &len);
    uintptr_t from = (uintptr_t)at & ~(uintptr_t)(PAGE - 1);
    size_t n = (uintptr_t)at + len - from;
    if (mincore((void *)from, n, here)) return 1; /* no way to tell */
    for (size_t k = 0; k < (n + PAGE - 1) / PAGE; k++) if (!(here[k] & 1)) return 0;
    return 1;
}
static void *read_art(void *arg) {
    (void)arg;
    pthread_mutex_lock(&A.m);
    for (;;) {
        while (!A.n && !A.quit) pthread_cond_wait(&A.ask, &A.m);
        if (A.quit) break;
        texture *t = A.list[0].t;
        int i = A.list[0].tile;
        memmove(A.list, A.list + 1, (size_t)--A.n * sizeof *A.list);
        A.reading = t;
        pthread_mutex_unlock(&A.m);
        size_t len;
        const uint8_t *at = tile_data(t, i, &len);
        /* The card takes about as long for 32 KB as for 4, and the tiles nearby are often next. */
        for (size_t from = (size_t)(at - t->map) & ~(size_t)(BLOCK - 1); from < (size_t)(at - t->map) + len; from += BLOCK)
            if (madvise((void *)(t->map + from), t->map_len - from < BLOCK ? t->map_len - from : BLOCK, MADV_WILLNEED)) break;
        for (size_t k = 0; k < len; k += PAGE) (void)*(volatile const uint8_t *)(at + k); /* this waits */
        (void)*(volatile const uint8_t *)(at + len - 1);
        pthread_mutex_lock(&A.m);
        __atomic_store_n(&t->asked[i], 0, __ATOMIC_RELEASE);
        A.reading = NULL;
        pthread_cond_broadcast(&A.got);
    }
    pthread_mutex_unlock(&A.m);
    return NULL;
}
void raster_start_reader(void) {
    pthread_condattr_t a;
    if (A.on) return;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&A.got, &a);
    A.quit = 0;
    A.on = !pthread_create(&A.thread, NULL, read_art, NULL);
}
void raster_stop_reader(void) {
    if (!A.on) return;
    pthread_mutex_lock(&A.m);
    A.quit = 1;
    pthread_cond_signal(&A.ask);
    pthread_mutex_unlock(&A.m);
    pthread_join(A.thread, NULL);
    for (; A.n > 0; A.n--) A.list[A.n - 1].t->asked[A.list[A.n - 1].tile] = 0;
    A.on = 0;
}
void raster_patience(int cache, int ms) { C[cache].patience = A.on ? ms : 0; }

/* Whether a tile of a file can be drawn now */
static int there(texture *t, int i, int c) {
    if (!C[c].patience) return 1;
    uint8_t *asked = &t->asked[i];
    if (!__atomic_load_n(asked, __ATOMIC_ACQUIRE)) {
        if (in_memory(t, i)) return 1;
        pthread_mutex_lock(&A.m);
        int room = A.n < ASKED;
        if (room && !__atomic_load_n(asked, __ATOMIC_RELAXED)) {
            A.list[A.n].t = t;
            A.list[A.n++].tile = i;
            __atomic_store_n(asked, 1, __ATOMIC_RELAXED);
            pthread_cond_signal(&A.ask);
        }
        pthread_mutex_unlock(&A.m);
        if (!room) return 0; /* ask again in the next frame */
    }
    if (C[c].waited < C[c].patience) {
        struct timespec from, until, now;
        clock_gettime(CLOCK_MONOTONIC, &from);
        until = from;
        until.tv_nsec += (long)((C[c].patience - C[c].waited) * 1e6); /* at most a second */
        if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
        pthread_mutex_lock(&A.m);
        while (__atomic_load_n(asked, __ATOMIC_RELAXED) && !pthread_cond_timedwait(&A.got, &A.m, &until)) {}
        pthread_mutex_unlock(&A.m);
        clock_gettime(CLOCK_MONOTONIC, &now);
        C[c].waited += (now.tv_sec - from.tv_sec) * 1e3 + (now.tv_nsec - from.tv_nsec) / 1e6;
    }
    uint8_t first = 1;
    if (!__atomic_load_n(asked, __ATOMIC_ACQUIRE)) return 1;
    if (__atomic_compare_exchange_n(asked, &first, 2, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) __atomic_fetch_add(&raster_tiles_late, 1, __ATOMIC_RELAXED);
    return 0;
}
static void forget_asked(texture *t) {
    pthread_mutex_lock(&A.m);
    int n = 0;
    for (int k = 0; k < A.n; k++) if (A.list[k].t != t) A.list[n++] = A.list[k];
    A.n = n;
    while (A.reading == t) pthread_cond_wait(&A.got, &A.m);
    pthread_mutex_unlock(&A.m);
}

static const uint32_t *get_tile(texture *t, int i, int c);
static void compose_tile(const texture *t, int i, int c, uint32_t *out) {
    texture *f = t->from;
    int across = (t->sw + T - 1) / T, columns = t->sw / 8, rows = t->sh / 8, fw = (f->sw + T - 1) / T;
    memset(out, 0, N * 4);
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) {
            int cx = i % across * 8 + x, cy = i / across * 8 + y;
            if (cx >= columns || cy >= rows) continue;
            const cell *e = &t->cells[cy * columns + cx];
            for (int v = 0; v < e->h;) { /* a piece may lie across several tiles */
                int sy = e->y + v, high = T - sy % T < e->h - v ? T - sy % T : e->h - v;
                for (int u = 0; u < e->w;) {
                    int sx = e->x + u, wide = T - sx % T < e->w - u ? T - sx % T : e->w - u;
                    const uint32_t *p = get_tile(f, sy / T * fw + sx / T, c);
                    if (p) for (int k = 0; k < high; k++)
                        memcpy(out + (y * 8 + e->dy + v + k) * T + x * 8 + e->dx + u, p + (sy % T + k) * T + sx % T, (size_t)wide * 4);
                    u += wide;
                }
                v += high;
            }
        }
}

/* The place for a new tile. When a frame needs more tiles than there is room for, the one unused for longest is the next
 * one needed: replacing it, every tile was loaded in every frame. Then the best to replace is one drawn a moment ago, which
 * is not needed until the next frame. The last few stay, as several sprites often take turns with the same tiles. */
enum { RECENT = 24 };
static int place(int c) {
    const slot_t *slots = C[c].slots;
    unsigned tick = C[c].tick, now = tick - C[c].now, before = tick - C[c].before, most = 0, least = ~0u; /* as ages */
    int oldest = 0, drawn = -1;
    for (int k = 0; k < nslots; k++) {
        if (!slots[k].t) return k;
        unsigned age = tick - slots[k].used;
        if (age >= most) { most = age; oldest = k; }
        if (age >= RECENT && age < least) { least = age; drawn = k; }
    }
    return most < before && least < now ? drawn : oldest;
}

/* NULL for an empty tile, or one that has to be left out for now */
static const uint32_t *get_tile(texture *t, int i, int c) {
    static uint32_t made[CACHES][N];
    if (t->cells ? !t->from || !t->filled[i] : !rd32(t->map + HEAD + i * 8 + 4)) return NULL;
    slot_t *slots = C[c].slots;
    int s = t->slot[c * t->tiles + i];
    unsigned f = __atomic_load_n(&frame, __ATOMIC_RELAXED);
    if (C[c].frame != f) { C[c].before = C[c].now; C[c].now = C[c].tick; C[c].frame = f; C[c].waited = 0; }
    if (s >= 0 && slots[s].partly && (slots[s].partly != f + 1 || !C[c].patience)) { /* try again to get all of it */
        t->slot[c * t->tiles + i] = -1;
        slots[s].t = NULL;
        s = -1;
    }
    if (s < 0) {
        unsigned absent = C[c].absent;
        if (t->cells) compose_tile(t, i, c, made[c]); /* first, as it may need places in the cache itself */
        else if (!there(t, i, c)) {
            C[c].absent++;
            __atomic_fetch_add(&raster_tiles_absent, 1, __ATOMIC_RELAXED);
            return NULL;
        }
        s = place(c);
        if (slots[s].t) slots[s].t->slot[c * slots[s].t->tiles + slots[s].tile] = -1;
        uint32_t *to = C[c].pool + (size_t)s * N;
        if (t->cells) { memcpy(to, made[c], N * 4); mark_tile(to, &C[c].marks[s]); }
        else decode_tile(t, i, to, &C[c].marks[s]);
        __atomic_store_n(&t->cached, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&raster_tile_loads, 1, __ATOMIC_RELAXED);
        slots[s].t = t;
        slots[s].tile = i;
        slots[s].partly = absent != C[c].absent ? f + 1 : 0;
        t->slot[c * t->tiles + i] = s;
        slots[s].used = C[c].now - 1;
    }
    if ((int)(slots[s].used - C[c].now) <= 0) __atomic_fetch_add(&raster_tiles_used, 1, __ATOMIC_RELAXED); /* first use in this frame */
    slots[s].used = ++C[c].tick;
    return C[c].pool + (size_t)s * N;
}

texture *texture_new(int w, int h, int scale) {
    texture *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->w = w; t->h = h; t->scale = scale;
    t->sw = (w + scale - 1) / scale; t->sh = (h + scale - 1) / scale;
    t->px = calloc((size_t)t->sw * t->sh, 4);
    if (!t->px) { free(t); return NULL; }
    t->blank = 1;
    return t;
}

texture *texture_map(const char *path) {
    struct stat st;
    texture *t = calloc(1, sizeof *t);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (!t || fd < 0 || fstat(fd, &st) || st.st_size < HEAD) goto fail;
    void *m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) goto fail;
    t->map = m;
    t->map_len = st.st_size;
    t->w = rd32(t->map + 4); t->h = rd32(t->map + 8); t->scale = rd32(t->map + 12);
    if (memcmp(t->map, "MTX2", 4) || t->w < 1 || t->h < 1 || t->w > 8192 || t->h > 8192 || t->scale < 1 || t->scale > 8) goto fail;
    t->sw = (t->w + t->scale - 1) / t->scale; t->sh = (t->h + t->scale - 1) / t->scale;
    uint32_t tiles = ((t->sw + T - 1) / T) * ((t->sh + T - 1) / T);
    if (rd32(t->map + 16) != tiles || HEAD + (size_t)tiles * 8 > t->map_len) goto fail;
    for (uint32_t i = 0; i < tiles; i++) {
        uint32_t off = rd32(t->map + HEAD + i * 8), kind = rd32(t->map + HEAD + i * 8 + 4);
        if (kind > 6 || off > t->map_len || bytes_of[kind] > t->map_len - off) goto fail;
    }
    t->tiles = tiles;
    t->slot = malloc(CACHES * tiles * sizeof *t->slot);
    t->asked = calloc(tiles, 1);
    if (!t->slot || !t->asked) goto fail;
    memset(t->slot, 255, CACHES * tiles * sizeof *t->slot);
    close(fd);
    return t;
fail:
    if (fd >= 0) close(fd);
    if (t && t->map) munmap((void *)t->map, t->map_len);
    if (t) { free(t->slot); free(t->asked); }
    free(t);
    return NULL;
}

/* of a pixel and its neighbours to the right and below */
static uint32_t average(const uint32_t *p, int row) {
    uint32_t v = 0;
    for (int c = 0; c < 32; c += 8) v |= ((p[0] >> c & 255) + (p[1] >> c & 255) + (p[row] >> c & 255) + (p[row + 1] >> c & 255) + 2) >> 2 << c;
    return v;
}
void texture_mips(texture *t) {
    int w = t->sw, h = t->sh;
    if (t->mip[0] || !t->map || w > 1024 || h > 1024 || w < 128 || h < 128 || w & (w - 1) || h & (h - 1)) return;
    mark_t unused;
    uint32_t *a = malloc((size_t)w * h), *b = malloc((size_t)w * h / 4), tile[N]; /* w / 2 * h / 2 * 4 bytes, then a quarter of that */
    if (!a || !b) { free(a); free(b); return; }
    for (int i = 0; i < t->tiles; i++) {
        if (rd32(t->map + HEAD + i * 8 + 4)) decode_tile(t, i, tile, &unused);
        else memset(tile, 0, sizeof tile);
        uint32_t *to = a + (size_t)(i / (w / T)) * (T / 2) * (w / 2) + i % (w / T) * (T / 2);
        for (int y = 0; y < T / 2; y++)
            for (int x = 0; x < T / 2; x++) to[(size_t)y * (w / 2) + x] = average(tile + y * 2 * T + x * 2, T);
    }
    for (int y = 0; y < h / 4; y++)
        for (int x = 0; x < w / 4; x++) b[(size_t)y * (w / 4) + x] = average(a + (size_t)y * 2 * (w / 2) + x * 2, w / 2);
    t->mip[0] = a;
    t->mip[1] = b;
}

static texture *grids;
int texture_set_grid(texture *t, texture *from, cell *cells) {
    int across = (t->sw + T - 1) / T, tiles = across * ((t->sh + T - 1) / T), columns = t->sw / 8, rows = t->sh / 8;
    if (t->px || t->map || t->cells || !from->map || from->scale != 1 || t->sw % 8 || t->sh % 8) return 0;
    for (int i = 0; i < columns * rows; i++) {
        const cell *e = &cells[i];
        if (e->w && (e->x < 0 || e->y < 0 || e->x + e->w > from->sw || e->y + e->h > from->sh || e->dx + e->w > 8 || e->dy + e->h > 8)) return 0;
    }
    t->slot = malloc(CACHES * tiles * sizeof *t->slot);
    t->filled = calloc(tiles, 1);
    if (!t->slot || !t->filled) return 0; /* texture_free releases them */
    memset(t->slot, 255, CACHES * tiles * sizeof *t->slot);
    for (int i = 0; i < columns * rows; i++) if (cells[i].w) t->filled[i / columns / 8 * across + i % columns / 8] = 1;
    t->tiles = tiles;
    t->cells = cells;
    t->from = from;
    t->next_grid = grids;
    grids = t;
    from->sourced = 1;
    return 1;
}

/* ---- pixels of render targets ----
 * Targets are often cleared twice, or cleared and then covered, and copied whole. So a clear is only noted until the
 * pixels matter, and a whole copy shares the pixels until one of the two changes. */
static void fill_row(uint32_t *p, uint32_t c, size_t n) {
#ifdef __ARM_NEON
    uint32x4_t v = vdupq_n_u32(c);
    for (; n >= 16; n -= 16, p += 16) { vst1q_u32(p, v); vst1q_u32(p + 4, v); vst1q_u32(p + 8, v); vst1q_u32(p + 12, v); }
#endif
    for (; n > 0; n--) *p++ = c;
}
enum { SPARES = 6 };
static struct { uint32_t *px; size_t size; } spare[SPARES]; /* large blocks would go back to Linux and be cleared again on every use */
static void drop_pixels(texture *t) {
    if (t->users && --*t->users) { t->users = NULL; t->px = NULL; return; }
    free(t->users);
    t->users = NULL;
    for (int i = 0; t->drawn && t->px && i < SPARES; i++) if (!spare[i].px) {
        spare[i].px = t->px;
        spare[i].size = (size_t)t->sw * t->sh;
        t->px = NULL;
    }
    free(t->px);
    t->px = NULL;
}
void texture_drop_spares(void) { for (int i = 0; i < SPARES; i++) { free(spare[i].px); spare[i].px = NULL; } }
void texture_own(texture *t, int keep) {
    if (!t->users) return;
    if (*t->users == 1) { free(t->users); t->users = NULL; return; }
    size_t n = (size_t)t->sw * t->sh;
    uint32_t *px = NULL;
    for (int i = 0; !px && i < SPARES; i++) if (spare[i].px && spare[i].size == n) { px = spare[i].px; spare[i].px = NULL; }
    if (!px && !(px = malloc(n * 4))) abort();
    if (keep) memcpy(px, t->px, n * 4);
    --*t->users;
    t->users = NULL;
    t->px = px;
}
void texture_settle(texture *t) {
    if (!t->pending) return;
    t->pending = 0;
    texture_own(t, 0);
    fill_row(t->px, t->fill, (size_t)t->sw * t->sh);
}
void texture_share(texture *t, texture *from) {
    t->pending = 0;
    if (t->px == from->px) return;
    if (!from->users) {
        from->users = malloc(sizeof *from->users);
        if (!from->users) abort();
        *from->users = 1;
    }
    drop_pixels(t);
    ++*from->users;
    t->users = from->users;
    t->px = from->px;
}

void texture_free(texture *t) {
    if (!t) return;
    if (t->cells) {
        texture **p = &grids;
        while (*p && *p != t) p = &(*p)->next_grid;
        if (*p) *p = t->next_grid;
    }
    if (t->sourced) for (texture *g = grids; g; g = g->next_grid) if (g->from == t) g->from = NULL;
    for (int k = 0; t->cached && k < nslots * CACHES; k++) {
        slot_t *slot = &C[k / nslots].slots[k % nslots];
        if (slot->t == t) slot->t = NULL;
    }
    if (t->asked) forget_asked(t);
    if (t->map) munmap((void *)t->map, t->map_len);
    free(t->asked);
    free(t->slot);
    free(t->mip[0]);
    free(t->mip[1]);
    free(t->cells);
    free(t->filled);
    drop_pixels(t);
    free(t);
}

uint32_t texture_get(texture *t, int x, int y) {
    if (t->px) return t->px[(size_t)y * t->sw + x];
    const uint32_t *p = get_tile(t, y / T * ((t->sw + T - 1) / T) + x / T, 0);
    return p ? p[y % T * T + x % T] : 0;
}

/* ---- blending ---- */
static inline uint32_t mul8(uint32_t a, uint32_t b) { uint32_t p = a * b; return (p + ((p + 128) >> 8) + 128) >> 8; }

static uint32_t factor(int blend, const uint32_t *s, const uint32_t *d, const uint32_t *k, int c) {
    switch (blend) {
    case 0: return 255;
    case 1: return 0;
    case 2: return s[c];
    case 3: return 255 - s[c];
    case 4: return s[3];
    case 5: return 255 - s[3];
    case 6: return d[c];
    case 7: return 255 - d[c];
    case 8: return d[3];
    case 9: return 255 - d[3];
    case 10: return k[c];
    case 11: return 255 - k[c];
    default: return c == 3 ? 255 : s[3] < 255 - d[3] ? s[3] : 255 - d[3];
    }
}

static uint32_t blend_px(const draw_state *st, uint32_t sp, uint32_t dp) {
    uint32_t s[4], d[4], k[4], out = 0;
    for (int c = 0; c < 4; c++) { s[c] = sp >> c * 8 & 255; d[c] = dp >> c * 8 & 255; k[c] = st->factor >> c * 8 & 255; }
    for (int c = 0; c < 4; c++) {
        int fn = c == 3 ? st->afunc : st->func;
        int a = mul8(s[c], factor(c == 3 ? st->asrc : st->src, s, d, k, c));
        int b = mul8(d[c], factor(c == 3 ? st->adst : st->dst, s, d, k, c)), v;
        if (fn == 1) v = a - b;
        else if (fn == 2) v = b - a;
        else if (fn == 3) v = s[c] > d[c] ? s[c] : d[c];
        else if (fn == 4) v = s[c] < d[c] ? s[c] : d[c];
        else v = a + b;
        out |= (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v) << c * 8;
    }
    return (out & st->mask) | (dp & ~st->mask);
}

/* 1 opaque, 2 premultiplied alpha, 3 additive with source alpha, 4 additive, 5 subtracted from the target, 0 anything
 * else. From 2 on, clear source pixels change nothing. 4 and 5 only touch the bits in keep. */
void raster_prepare(draw_state *s) {
    int alpha = s->mask >> 24 != 0; /* the target's alpha may change */
    s->kind = 0;
    s->keep = s->mask;
    if (s->src == 0 && s->dst == 0 && (s->func == 0 || s->func == 2) && (!alpha || (s->afunc == 0 && s->adst == 0 && (s->asrc == 1 || (s->asrc == 0 && s->func == 0))))) {
        s->kind = s->func ? 5 : 4;
        if (s->asrc == 1) s->keep &= 0xffffffu;
        return;
    }
    if (s->mask != 0xffffffffu || s->func || s->afunc || s->src != s->asrc || s->dst != s->adst) return;
    if (s->src == 0) s->kind = s->dst == 1 ? 1 : s->dst == 5 ? 2 : 0;
    else if (s->src == 4 && s->dst == 0) s->kind = 3;
}

/* Whole pixels at once; the results equal blend_px's. */
static inline uint32_t scale_px(uint32_t p, uint32_t a) {
    uint32_t x = (p & 0xff00ffu) * a, y = (p >> 8 & 0xff00ffu) * a;
    x += (x + 0x800080u) >> 8 & 0xff00ffu;
    y += (y + 0x800080u) >> 8 & 0xff00ffu;
    return ((x + 0x800080u) >> 8 & 0xff00ffu) | ((y + 0x800080u) & 0xff00ff00u);
}
static inline uint32_t add_px(uint32_t a, uint32_t b) {
#ifdef __ARM_FEATURE_SIMD32
    __asm__("uqadd8 %0, %0, %1" : "+r"(a) : "r"(b));
    return a;
#else
    uint32_t x = (a & 0xff00ffu) + (b & 0xff00ffu), y = (a >> 8 & 0xff00ffu) + (b >> 8 & 0xff00ffu);
    x |= 0x1000100u - (x >> 8 & 0xff00ffu);
    y |= 0x1000100u - (y >> 8 & 0xff00ffu);
    return (x & 0xff00ffu) | (y & 0xff00ffu) << 8;
#endif
}
static inline uint32_t sub_px(uint32_t a, uint32_t b) {
#ifdef __ARM_FEATURE_SIMD32
    __asm__("uqsub8 %0, %0, %1" : "+r"(a) : "r"(b));
    return a;
#else
    uint32_t x = ((a & 0xff00ffu) | 0x1000100u) - (b & 0xff00ffu), y = ((a >> 8 & 0xff00ffu) | 0x1000100u) - (b >> 8 & 0xff00ffu);
    return (x & (x >> 8 & 0x10001u) * 255) | (y & (y >> 8 & 0x10001u) * 255) << 8;
#endif
}
static void compose_few(int fast, uint32_t keep, uint32_t *d, const uint32_t *s, int n) {
    switch (fast) {
    case 2:
        for (; n > 0; n--, d++, s++) {
            uint32_t c = *s;
            if (c >> 24 == 255) *d = c;
            else if (c) *d = add_px(scale_px(*d, 255 - (c >> 24)), c);
        }
        return;
    case 3: for (; n > 0; n--, d++, s++) if (*s >> 24) *d = add_px(*d, scale_px(*s, *s >> 24)); return;
    case 4: for (; n > 0; n--, d++, s++) *d = add_px(*d, *s & keep); return;
    default: for (; n > 0; n--, d++, s++) *d = sub_px(*d, *s & keep);
    }
}

static void tint_row(uint32_t *p, int n, uint32_t tint) {
    if (tint == 0xffffffffu) return;
#ifdef __ARM_NEON
#define MUL(a, b) ({ uint16x8_t q_ = vmull_u8(a, b); vrshrn_n_u16(vrsraq_n_u16(q_, q_, 8), 8); })
    uint8x8_t t = vreinterpret_u8_u32(vdup_n_u32(tint));
    for (; n >= 8; n -= 8, p += 8) { /* side by side, so that no step waits for the one before */
        uint8x16_t v = vld1q_u8((uint8_t *)p), w = vld1q_u8((uint8_t *)(p + 4));
        uint16x8_t a = vmull_u8(vget_low_u8(v), t), b = vmull_u8(vget_high_u8(v), t), c = vmull_u8(vget_low_u8(w), t), d = vmull_u8(vget_high_u8(w), t);
        a = vrsraq_n_u16(a, a, 8); b = vrsraq_n_u16(b, b, 8); c = vrsraq_n_u16(c, c, 8); d = vrsraq_n_u16(d, d, 8);
        vst1q_u8((uint8_t *)p, vcombine_u8(vrshrn_n_u16(a, 8), vrshrn_n_u16(b, 8)));
        vst1q_u8((uint8_t *)(p + 4), vcombine_u8(vrshrn_n_u16(c, 8), vrshrn_n_u16(d, 8)));
    }
    for (; n >= 2; n -= 2, p += 2) vst1_u8((uint8_t *)p, MUL(vld1_u8((uint8_t *)p), t));
#endif
    for (; n > 0; n--, p++) {
        uint32_t v = 0;
        if (!*p) continue;
        for (int c = 0; c < 32; c += 8) v |= mul8(*p >> c & 255, tint >> c & 255) << c;
        *p = v;
    }
}

/* p *= c, pixel by pixel */
static void multiply_row(uint32_t *p, const uint32_t *c, int n) {
#ifdef __ARM_NEON
    for (; n >= 2; n -= 2, p += 2, c += 2) vst1_u8((uint8_t *)p, MUL(vld1_u8((uint8_t *)p), vld1_u8((const uint8_t *)c)));
#endif
    for (; n > 0; n--, p++, c++) {
        uint32_t v = 0;
        for (int k = 0; k < 32; k += 8) v |= mul8(*p >> k & 255, *c >> k & 255) << k;
        *p = v;
    }
}

#ifdef __ARM_NEON
/* v times one of XNA's blend factors */
static inline uint8x8_t scaled(uint8x8_t v, int blend, const uint8x8x4_t *s, const uint8x8x4_t *d, uint32_t k, int c) {
    uint8x8_t f;
    switch (blend) {
    case 0: return v;
    case 1: return vdup_n_u8(0);
    case 2: f = s->val[c]; break;
    case 3: f = vmvn_u8(s->val[c]); break;
    case 4: f = s->val[3]; break;
    case 5: f = vmvn_u8(s->val[3]); break;
    case 6: f = d->val[c]; break;
    case 7: f = vmvn_u8(d->val[c]); break;
    case 8: f = d->val[3]; break;
    case 9: f = vmvn_u8(d->val[3]); break;
    case 10: f = vdup_n_u8(k >> c * 8 & 255); break;
    case 11: f = vdup_n_u8(~(k >> c * 8) & 255); break;
    default: if (c == 3) return v; f = vmin_u8(s->val[3], vmvn_u8(d->val[3]));
    }
    return MUL(v, f);
}
#endif

#ifdef __ARM_NEON
/* Two pixels with premultiplied alpha over the target */
static inline void blend_two(uint32_t *d, uint8x8_t s) {
    uint8x8_t rest = vmvn_u8(vtbl1_u8(s, vcreate_u8(0x0707070703030303ull)));
    vst1_u8((uint8_t *)d, vqadd_u8(s, MUL(vld1_u8((const uint8_t *)d), rest)));
}
#endif

static void compose(const draw_state *st, int fast, uint32_t *d, const uint32_t *s, int n) {
    if (fast == 1) { memcpy(d, s, (size_t)n * 4); return; }
#ifdef __ARM_NEON
    if (fast >= 4) {
        uint8x16_t keep = vreinterpretq_u8_u32(vdupq_n_u32(st->keep));
        for (; n >= 8; n -= 8, d += 8, s += 8) {
            __builtin_prefetch(s + 40);
            __builtin_prefetch(d + 40, 1);
            uint8x16_t a = vandq_u8(vld1q_u8((const uint8_t *)s), keep), b = vandq_u8(vld1q_u8((const uint8_t *)(s + 4)), keep);
            uint8x16_t x = vld1q_u8((const uint8_t *)d), y = vld1q_u8((const uint8_t *)(d + 4));
            vst1q_u8((uint8_t *)d, fast == 4 ? vqaddq_u8(x, a) : vqsubq_u8(x, a));
            vst1q_u8((uint8_t *)(d + 4), fast == 4 ? vqaddq_u8(y, b) : vqsubq_u8(y, b));
        }
    }
    for (; n >= 8; n -= 8, d += 8, s += 8) {
        __builtin_prefetch(s + 40);
        __builtin_prefetch(d + 40, 1);
        if (fast) { /* clear pixels change nothing; solid ones hide the target. A mixed block is given up at its second pixel. */
            uint32_t c = s[0];
            if (!c) {
                if (!(s[1] | s[2] | s[3] | s[4] | s[5] | s[6] | s[7])) continue;
            } else if (fast == 2 && c >> 24 == 255 && (s[1] & s[2] & s[3] & s[4] & s[5] & s[6] & s[7]) >> 24 == 255) { memcpy(d, s, 32); continue; }
        }
        uint8x8x4_t a = vld4_u8((const uint8_t *)s), b = vld4_u8((const uint8_t *)d), o;
        uint8x8_t sa = a.val[3], ia = vmvn_u8(sa);
        if (fast)
            for (int c = 0; c < 4; c++)
                o.val[c] = fast == 2 ? vqadd_u8(a.val[c], MUL(b.val[c], ia)) : vqadd_u8(MUL(a.val[c], sa), b.val[c]);
        else
            for (int c = 0; c < 4; c++) {
                if (!(st->mask >> c * 8 & 1)) { o.val[c] = b.val[c]; continue; }
                int fn = c == 3 ? st->afunc : st->func;
                uint8x8_t x = scaled(a.val[c], c == 3 ? st->asrc : st->src, &a, &b, st->factor, c);
                uint8x8_t y = scaled(b.val[c], c == 3 ? st->adst : st->dst, &a, &b, st->factor, c);
                o.val[c] = fn == 1 ? vqsub_u8(x, y) : fn == 2 ? vqsub_u8(y, x) : fn == 3 ? vmax_u8(a.val[c], b.val[c])
                         : fn == 4 ? vmin_u8(a.val[c], b.val[c]) : vqadd_u8(x, y);
            }
        vst4_u8((uint8_t *)d, o);
    }
    if (fast == 2) /* the ends of rows and small sprites */
        for (; n >= 2; n -= 2, d += 2, s += 2) {
            if (!(s[0] | s[1])) continue;
            blend_two(d, vld1_u8((const uint8_t *)s));
        }
    if (!fast && n > 2) { /* the general case is slow pixel by pixel: go through a full block */
        uint32_t a[8] = {0}, b[8] = {0};
        for (int i = 0; i < n; i++) { a[i] = s[i]; b[i] = d[i]; }
        compose(st, 0, b, a, 8);
        for (int i = 0; i < n; i++) d[i] = b[i];
        return;
    }
#endif
    if (fast) { compose_few(fast, st->keep, d, s, n); return; }
    for (; n > 0; n--, d++, s++) *d = blend_px(st, *s, *d);
}
/* tint_row and compose for premultiplied alpha, in one go and without a copy. Black outlines are common. */
static void compose_tinted(const draw_state *st, uint32_t *d, const uint32_t *s, int n, uint32_t tint) {
#ifdef __ARM_NEON
    uint8x8_t t = vreinterpret_u8_u32(vdup_n_u32(tint)), none = vdup_n_u8(0);
    uint8x8_t r = vdup_lane_u8(t, 0), g = vdup_lane_u8(t, 1), b = vdup_lane_u8(t, 2), a = vdup_lane_u8(t, 3);
    int black = !(tint & 0xffffff), solid = tint >> 24 == 255;
    for (; n >= 8; n -= 8, d += 8, s += 8) {
        if (!(s[0] | s[1] | s[2] | s[3] | s[4] | s[5] | s[6] | s[7])) continue;
        uint8x8x4_t p = vld4_u8((const uint8_t *)s), q = vld4_u8((const uint8_t *)d);
        uint8x8_t alpha = solid ? p.val[3] : MUL(p.val[3], a), rest = vmvn_u8(alpha);
        q.val[0] = vqadd_u8(MUL(q.val[0], rest), black ? none : MUL(p.val[0], r));
        q.val[1] = vqadd_u8(MUL(q.val[1], rest), black ? none : MUL(p.val[1], g));
        q.val[2] = vqadd_u8(MUL(q.val[2], rest), black ? none : MUL(p.val[2], b));
        q.val[3] = vqadd_u8(MUL(q.val[3], rest), alpha);
        vst4_u8((uint8_t *)d, q);
    }
    for (; n >= 2; n -= 2, d += 2, s += 2)
        if (s[0] | s[1]) blend_two(d, MUL(vld1_u8((const uint8_t *)s), t));
#endif
    while (n > 0) {
        uint32_t copy[16];
        int run = n < 16 ? n : 16;
        for (int i = 0; i < run; i++) copy[i] = s[i];
        tint_row(copy, run, tint);
        compose(st, 2, d, copy, run);
        n -= run; d += run; s += run;
    }
}
/* Most of the game's art is cut out: every pixel is either clear or solid, and nothing has to be mixed. */
static void compose_cut(uint32_t *d, const uint32_t *s, int n) {
#ifdef __ARM_NEON
    for (; n >= 8; n -= 8, d += 8, s += 8) {
        uint32x4_t a = vld1q_u32(s), b = vld1q_u32(s + 4);
        vst1q_u32(d, vbslq_u32(vtstq_u32(a, a), a, vld1q_u32(d)));
        vst1q_u32(d + 4, vbslq_u32(vtstq_u32(b, b), b, vld1q_u32(d + 4)));
    }
#endif
    for (; n > 0; n--, d++, s++) if (*s) *d = *s;
}
/* The same with a tint that is not see-through */
static void compose_cut_tinted(uint32_t *d, const uint32_t *s, int n, uint32_t tint) {
#ifdef __ARM_NEON
    uint8x8_t t = vreinterpret_u8_u32(vdup_n_u32(tint));
    int black = tint == 0xff000000u;
    for (; n >= 4; n -= 4, d += 4, s += 4) {
        uint32x4_t a = vld1q_u32(s), c = vdupq_n_u32(tint);
        if (!black) {
            uint8x16_t v = vreinterpretq_u8_u32(a);
            c = vreinterpretq_u32_u8(vcombine_u8(MUL(vget_low_u8(v), t), MUL(vget_high_u8(v), t)));
        }
        vst1q_u32(d, vbslq_u32(vtstq_u32(a, a), c, vld1q_u32(d)));
    }
#endif
    for (; n > 0; n--, d++, s++) if (*s) { uint32_t c = *s; tint_row(&c, 1, tint); *d = c; }
}
/* A row of a shape that may have to clear its row of the target first */
static inline void put(const draw_state *st, int fast, uint32_t *d, const uint32_t *s, int n) {
    if (st->lazy && fast != 1) fill_row(d, st->under, n);
    compose(st, fast, d, s, n);
}

/* ---- polygons ---- */
/* The Cortex-A7 has no rounding instruction, so libm's floorf would be a function call. */
static inline int ifloor(float v) { int i = (int)v; return i - (v < (float)i); }
static inline int iceil(float v) { int i = (int)v; return i + (v > (float)i); }

/* Edges are worked out the same way everywhere, so that neighbouring shapes meet exactly. */
static inline float slope_of(const vertex *a, const vertex *b) { return b->y > a->y ? (b->x - a->x) / (b->y - a->y) : 0; }
static inline float along(const vertex *a, float slope, float y) { return a->x + slope * (y - a->y); }

static inline int wrap_i(int v, int n, int wrap) {
    if (v >= 0 && v < n) return v;
    if (!wrap) return v < 0 ? 0 : n - 1;
    v %= n;
    return v < 0 ? v + n : v;
}

static void fetch_row(const draw_state *s, float u, float v, float du, float dv, uint32_t *out, int n) {
    texture *t = s->tex;
    int tw = (t->sw + T - 1) / T, last = -1;
    const uint32_t *p = NULL;
    int iu = ifloor(u), iv = ifloor(v);
    if (du == 1 && dv == 0 && (s->wrap_u || (iu >= 0 && iu + n <= t->sw))) { /* unscaled sprite: copy runs */
        iv = wrap_i(iv, t->sh, s->wrap_v);
        iu = wrap_i(iu, t->sw, s->wrap_u);
        while (iu + n > t->sw) { /* repeating art, such as the snow over the menus */
            int run = t->sw - iu;
            fetch_row(s, (float)iu, (float)iv, 1, 0, out, run);
            out += run; n -= run; iu = 0;
        }
        if (t->px) { memcpy(out, t->px + (size_t)iv * t->sw + iu, (size_t)n * 4); return; }
        while (n > 0) {
            int run = T - iu % T;
            if (run > n) run = n;
            p = get_tile(t, iv / T * tw + iu / T, s->cache);
            if (p) memcpy(out, p + iv % T * T + iu % T, (size_t)run * 4);
            else memset(out, 0, (size_t)run * 4);
            out += run; iu += run; n -= run;
        }
        return;
    }
    if (s->wrap_u && (u < 0 || u + du * n < 0 || u >= t->sw || u + du * n >= t->sw)) u -= (float)t->sw * ifloor(u / t->sw);
    if (s->wrap_v && (v < 0 || v + dv * n < 0 || v >= t->sh || v + dv * n >= t->sh)) v -= (float)t->sh * ifloor(v / t->sh);
    if (fabsf(u) + fabsf(du) * n > 32000 || fabsf(v) + fabsf(dv) * n > 32000) { memset(out, 0, (size_t)n * 4); return; }
    int fu = (int)(u * 65536), fv = (int)(v * 65536), su = ifloor(du * 65536 + 0.5f), sv = ifloor(dv * 65536 + 0.5f);
    if (u < 0) fu = ifloor(u * 65536);
    if (v < 0) fv = ifloor(v * 65536);
    int eu = fu + su * (n - 1), ev = fv + sv * (n - 1);
    int inside = fu >= 0 && eu >= 0 && fu >> 16 < t->sw && eu >> 16 < t->sw && fv >= 0 && ev >= 0 && fv >> 16 < t->sh && ev >> 16 < t->sh;
    if (t->px && sv == 0) {
        const uint32_t *line = t->px + (size_t)wrap_i(fv >> 16, t->sh, s->wrap_v) * t->sw;
        if (inside && su == 32768) { /* doubled */
            int i = 0;
            if (fu >> 15 & 1) { out[i++] = line[fu >> 16]; fu += su; }
            const uint32_t *p2 = line + (fu >> 16);
#ifdef __ARM_NEON
            for (; i + 8 <= n; i += 8, p2 += 4) {
                uint32x4x2_t two = {{vld1q_u32(p2), vld1q_u32(p2)}};
                vst2q_u32(out + i, two);
            }
#endif
            for (; i < n; i += 2, p2++) {
                out[i] = *p2;
                if (i + 1 < n) out[i + 1] = *p2;
            }
        } else if (inside) for (int i = 0; i < n; i++, fu += su) out[i] = line[fu >> 16];
        else for (int i = 0; i < n; i++, fu += su) out[i] = line[wrap_i(fu >> 16, t->sw, s->wrap_u)];
        return;
    }
    if (t->px && inside) {
        for (int i = 0; i < n; i++, fu += su, fv += sv) out[i] = t->px[(size_t)(fv >> 16) * t->sw + (fu >> 16)];
        return;
    }
    if (inside && !((fu ^ eu) >> 22 | (fv ^ ev) >> 22)) { /* a small turned sprite, within one tile */
        p = get_tile(t, (fv >> 22) * tw + (fu >> 22), s->cache);
        if (p) for (int i = 0; i < n; i++, fu += su, fv += sv) out[i] = p[(fv >> 10 & 63 << 6) | (fu >> 16 & 63)];
        else memset(out, 0, (size_t)n * 4);
        return;
    }
    for (int i = 0; i < n; i++, fu += su, fv += sv) {
        int x = fu >> 16, y = fv >> 16;
        if (!inside) { x = wrap_i(x, t->sw, s->wrap_u); y = wrap_i(y, t->sh, s->wrap_v); }
        if (t->px) { out[i] = t->px[(size_t)y * t->sw + x]; continue; }
        int k = (y >> 6) * tw + (x >> 6);
        if (k != last) { p = get_tile(t, k, s->cache); last = k; }
        out[i] = p ? p[(y & 63) << 6 | (x & 63)] : 0;
    }
}

/* Which column of the texture each pixel of a row shows, as fetch_row works it out. 0: leave it to fetch_row. */
static int scaled_columns(const draw_state *s, float u, float du, uint16_t *column, int n) {
    const texture *t = s->tex;
    if (!t->map || t->px || du == 1 || t->sw > 65535) return 0;
    if (s->wrap_u && (u < 0 || u + du * n < 0 || u >= t->sw || u + du * n >= t->sw)) u -= (float)t->sw * ifloor(u / t->sw);
    if (!(fabsf(u) + fabsf(du) * n <= 32000)) return 0;
    int fu = ifloor(u * 65536), su = ifloor(du * 65536 + 0.5f);
    for (int i = 0; i < n; i++, fu += su) column[i] = wrap_i(fu >> 16, t->sw, s->wrap_u);
    return 1;
}
/* Returns 0 if all of the row is clear */
static int fetch_columns(const draw_state *s, int line, const uint16_t *column, uint32_t *out, int n) {
    texture *t = s->tex;
    uint32_t any = 0;
    line = wrap_i(line, t->sh, s->wrap_v);
    for (int i = 0; i < n;) {
        int k = column[i] / T;
        const uint32_t *p = get_tile(t, line / T * ((t->sw + T - 1) / T) + k, s->cache);
        if (p) p += line % T * T;
        for (; i < n && column[i] / T == k; i++) any |= out[i] = p ? p[column[i] % T] : 0;
    }
    return any != 0;
}

static int is_upright(const vertex *v, int n);
static float snap(float v) { float r = (float)ifloor(v + 0.5f); return fabsf(v - r) < 1e-4f ? r : v; }

/* Unscaled, upright and fully inside the texture: blend straight from the source pixels. */
static void blit(const draw_state *s, int fast, int x0, int y0, int x1, int y1, int u, int v, uint32_t tint) {
    texture *t = s->tex, *d = s->target;
    int tw = (t->sw + T - 1) / T;
    for (int y = y0; y < y1;) {
        int tv = v + y - y0, rows = t->px ? y1 - y : T - tv % T;
        if (rows > y1 - y) rows = y1 - y;
        if (s->lazy && fast != 1) for (int k = 0; k < rows; k++) fill_row(d->px + (size_t)(y + k) * d->sw + x0, s->under, x1 - x0);
        for (int x = x0; x < x1;) {
            int tu = u + x - x0, cols = t->px ? x1 - x : T - tu % T, stride = t->px ? t->sw : T;
            if (cols > x1 - x) cols = x1 - x;
            if (cols > RUN) cols = RUN;
            const uint32_t *p = t->px ? t->px + (size_t)tv * t->sw + tu : get_tile(t, tv / T * tw + tu / T, s->cache);
            if (p && !t->px) p += tv % T * T + tu % T;
            if (p && !t->px && fast >= 2) { /* skip clear pixels, copy solid ones */
                int a = tu % T, b = a + cols, m = 0xff << (a >> 3) & 0xff >> (7 - ((b - 1) >> 3)), slot = (int)((p - C[s->cache].pool) / N);
                const mark_t *mark = &C[s->cache].marks[slot];
                int cut = fast == 2 && !mark->half && tint >> 24 == 255;
                for (int k = 0; k < rows; k++) {
                    const uint32_t *src = p + k * T;
                    uint32_t *dst = d->px + (size_t)(y + k) * d->sw + x, copy[T];
                    int e = mark->empty[tv % T + k], o = mark->opaque[tv % T + k];
                    __builtin_prefetch(src + 2 * T);
                    if ((e & m) == m) continue;
                    __builtin_prefetch(dst + 2 * d->sw, 1);
                    int plain = fast == 2 && tint == 0xffffffffu;
                    if (cut && !(plain && cols > 16)) {
                        if (plain) compose_cut(dst, src, cols);
                        else compose_cut_tinted(dst, src, cols, tint);
                        continue;
                    }
                    if (cols <= 16 && !plain && fast == 2) compose_tinted(s, dst, src, cols, tint);
                    else if (cols <= 16 && !plain) {
                        memcpy(copy, src, (size_t)cols * 4);
                        tint_row(copy, cols, tint);
                        compose(s, fast, dst, copy, cols);
                    } else if (plain && (o & m) == m) memcpy(dst, src, (size_t)cols * 4);
                    else if (cols <= 16) compose(s, 2, dst, src, cols);
                    else
                        for (int i = a; i < b;) {
                            if (!plain) o = 0;
                            int q = i >> 3, kind = (e >> q & 1) | (o >> q & 1) << 1;
                            do q++; while (q < 8 && ((e >> q & 1) | (o >> q & 1) << 1) == kind);
                            int end = q * 8 < b ? q * 8 : b;
                            if (kind == 2) memcpy(dst + i - a, src + i - a, (size_t)(end - i) * 4);
                            else if (!kind && cut) compose_cut(dst + i - a, src + i - a, end - i);
                            else if (!kind && tint == 0xffffffffu) compose(s, fast, dst + i - a, src + i - a, end - i);
                            else if (!kind && fast == 2) compose_tinted(s, dst + i - a, src + i - a, end - i, tint);
                            else if (!kind) {
                                memcpy(copy, src + i - a, (size_t)(end - i) * 4);
                                tint_row(copy, end - i, tint);
                                compose(s, fast, dst + i - a, copy, end - i);
                            }
                            i = end;
                        }
                }
            } else if (p || fast < 2) {
                uint32_t row[RUN];
                if (!p) memset(row, 0, (size_t)cols * 4);
                for (int k = 0; k < rows; k++) {
                    const uint32_t *src = p ? p + (size_t)k * stride : row;
                    if (p && tint != 0xffffffffu) { memcpy(row, src, (size_t)cols * 4); tint_row(row, cols, tint); src = row; }
                    compose(s, fast, d->px + (size_t)(y + k) * d->sw + x, src, cols);
                }
            }
            x += cols;
        }
        y += rows;
    }
}

/* Vertex colours along a row, from the plane equations in g[2..5] */
static void gradient_row(uint32_t *out, int n, float g[6][3], float fx, float fy) {
    int32_t c[4], step[4];
    for (int a = 0; a < 4; a++) {
        c[a] = (int32_t)((g[a + 2][0] + g[a + 2][1] * fx + g[a + 2][2] * fy + 0.5f) * 65536);
        step[a] = (int32_t)(g[a + 2][1] * 65536);
    }
#ifdef __ARM_NEON
    int32x4_t v = vld1q_s32(c), dv = vld1q_s32(step), next = vaddq_s32(v, dv), twice = vaddq_s32(dv, dv);
    int i = 0;
    for (; i + 2 <= n; i += 2, v = vaddq_s32(v, twice), next = vaddq_s32(next, twice))
        vst1_u8((uint8_t *)(out + i), vqmovun_s16(vcombine_s16(vqshrn_n_s32(v, 16), vqshrn_n_s32(next, 16))));
    if (i < n) {
        int16x4_t h = vqshrn_n_s32(v, 16);
        out[i] = vget_lane_u32(vreinterpret_u32_u8(vqmovun_s16(vcombine_s16(h, h))), 0);
    }
#else
    for (int i = 0; i < n; i++) {
        out[i] = 0;
        for (int a = 0; a < 4; a++) {
            int q = c[a] >> 16;
            out[i] |= (uint32_t)(q < 0 ? 0 : q > 255 ? 255 : q) << a * 8;
            c[a] = (int32_t)((uint32_t)c[a] + (uint32_t)step[a]);
        }
    }
#endif
}

#ifdef __ARM_NEON
/* A textured triangle whose corners differ in colour, with premultiplied alpha. Light effects are strips of such triangles,
 * tall and a few pixels wide: here a row needs little to begin, and each pixel is read, coloured and blended at once. */
static void shaded_triangle(const draw_state *s, const vertex *v, float g[6][3], int cx0, int cx1, int y0, int y1) {
    texture *t = s->tex, *d = s->target;
    int tw = (t->sw + T - 1) / T, at = -1;
    int mu = s->wrap_u && !(t->sw & (t->sw - 1)) ? t->sw - 1 : 0, mv = s->wrap_v && !(t->sh & (t->sh - 1)) ? t->sh - 1 : 0;
    const uint32_t *tile = NULL;
    /* repeating art: begin near the first copy, where the fractions are exact */
    float u0 = g[0][0] + 1e-3f, v0 = g[1][0] + 1e-3f;
    if (s->wrap_u) u0 -= (float)t->sw * ifloor(u0 / t->sw);
    if (s->wrap_v) v0 -= (float)t->sh * ifloor(v0 / t->sh);
    int su = ifloor(g[0][1] * 65536 + 0.5f), sv = ifloor(g[1][1] * 65536 + 0.5f);
    float32x4_t c0 = {g[2][0] + 0.5f, g[3][0] + 0.5f, g[4][0] + 0.5f, g[5][0] + 0.5f};
    float32x4_t cx = {g[2][1], g[3][1], g[4][1], g[5][1]}, cy = {g[2][2], g[3][2], g[4][2], g[5][2]};
    int32x4_t step = vcvtq_n_s32_f32(cx, 16), twice = vaddq_s32(step, step);
    /* one edge spans all rows, the other two follow each other */
    const vertex *top = v, *mid = v + 1, *low = v + 2, *c;
    if (mid->y < top->y) { c = top; top = mid; mid = c; }
    if (low->y < mid->y) { c = mid; mid = low; low = c; }
    if (mid->y < top->y) { c = top; top = mid; mid = c; }
    float whole = slope_of(top, low), upper = slope_of(top, mid), lower = slope_of(mid, low);
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f, xa = along(top, whole, yc), xb = yc < mid->y ? along(top, upper, yc) : along(mid, lower, yc);
        int x0 = iceil(least(xa, xb) - 0.5f), x1 = iceil(most(xa, xb) - 0.5f);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        if (x0 >= x1) continue;
        float fx = x0 + 0.5f - v[0].x, fy = yc - v[0].y;
        int fu = ifloor((u0 + g[0][1] * fx + g[0][2] * fy) * 65536), fv = ifloor((v0 + g[1][1] * fx + g[1][2] * fy) * 65536);
        int32x4_t colour = vcvtq_n_s32_f32(vaddq_f32(c0, vaddq_f32(vmulq_n_f32(cx, fx), vmulq_n_f32(cy, fy))), 16), next = vaddq_s32(colour, step);
        uint32_t *to = d->px + (size_t)y * d->sw + x0;
        for (int left = x1 - x0; left > 0; left -= 2, to += 2, colour = vaddq_s32(colour, twice), next = vaddq_s32(next, twice)) {
            uint32_t p[2] = {0, 0};
            for (int i = 0; i < 2 && i < left; i++, fu += su, fv += sv) {
                int x = fu >> 16, w = fv >> 16;
                x = mu ? x & mu : wrap_i(x, t->sw, s->wrap_u);
                w = mv ? w & mv : wrap_i(w, t->sh, s->wrap_v);
                int k = (w >> 6) * tw + (x >> 6);
                if (k != at) { tile = get_tile(t, k, s->cache); at = k; }
                if (tile) p[i] = tile[(w & 63) << 6 | (x & 63)];
            }
            if (!(p[0] | p[1])) continue;
            uint8x8_t light = vqmovun_s16(vcombine_s16(vqshrn_n_s32(colour, 16), vqshrn_n_s32(next, 16)));
            uint8x8_t q = MUL(vcreate_u8((uint64_t)p[1] << 32 | p[0]), light);
            if (left > 1) blend_two(to, q);
            else {
                uint32_t two[2] = {*to, 0};
                blend_two(two, q);
                *to = two[0];
            }
        }
    }
}
#endif

/* The four black sprites of RASTER_OUTLINE at once: draw the picture aside, then fill what is next to its pixels.
 * Returns 0 if that would not look the same. */
static int outline(const draw_state *s, const vertex *v) {
    float xmin = v[0].x, xmax = v[0].x, ymin = v[0].y, ymax = v[0].y;
    for (int i = 0; i < 4; i++) {
        if (!(fabsf(v[i].x) < 16000 && fabsf(v[i].y) < 16000)) return 0;
        xmin = least(xmin, v[i].x); xmax = most(xmax, v[i].x);
        ymin = least(ymin, v[i].y); ymax = most(ymax, v[i].y);
    }
    int left = ifloor(xmin), top = ifloor(ymin), w = iceil(xmax) - left, h = iceil(ymax) - top;
    if (w > 62 || h > 62 || s->lazy || s->depth || s->target->scale != 1 || !s->tex || !s->tex->map) return 0;
    if (left + w < s->cx0 || left > s->cx1 || top + h < s->cy0 || top > s->cy1) return 1;
    uint32_t px[64 * 64];
    uint64_t rows[66] = {0}, *row = rows + 1; /* bit x + 1 of row y: is there a pixel? */
    texture aside = {.w = 64, .h = 64, .scale = 1, .sw = 64, .sh = 64, .px = px};
    draw_state to = *s;
    vertex c[4];
    memset(px, 0, (size_t)h * 64 * 4);
    to.target = &aside;
    to.cx0 = to.cy0 = 0; to.cx1 = 64; to.cy1 = h;
    for (int i = 0; i < 4; i++) { c[i] = v[i]; c[i].x -= left; c[i].y -= top; c[i].color = 0xffffffffu; }
    raster_poly(&to, c, 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = px[y * 64 + x];
            if (!p) continue;
            if (p >> 24 != 255) return 0;
            row[y] |= 2ull << x;
        }
    int from = s->cx0 - left + 1, to_x = s->cx1 - left + 1;
    uint64_t inside = from <= 0 ? ~0ull : from > 63 ? 0 : ~0ull << from;
    if (to_x < 64) inside &= to_x <= 0 ? 0 : ~(~0ull << to_x);
    for (int y = top - 1 < s->cy0 ? s->cy0 - top : -1; y <= h && top + y < s->cy1; y++) {
        uint64_t near = ((y >= 0 && y < h ? row[y] << 1 | row[y] >> 1 : 0) | (y > 0 ? row[y - 1] : 0) | (y < h - 1 ? row[y + 1] : 0)) & inside;
        uint32_t *d = s->target->px + (ptrdiff_t)(top + y) * s->target->sw + left - 1;
        while (near) {
            int a = __builtin_ctzll(near), n = ~(near >> a) ? __builtin_ctzll(~(near >> a)) : 64;
            near &= near + (1ull << a);
            for (int i = a; i < a + n; i++) d[i] = 0xff000000u;
        }
    }
    return 1;
}

void raster_poly(const draw_state *s, const vertex *v, int n) {
    if (v[0].color == RASTER_OUTLINE && s->kind == 2) {
        if (n == 4 && outline(s, v)) return;
        static const float way[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
        for (int k = 0; k < 4; k++) {
            vertex c[4];
            for (int i = 0; i < n; i++) {
                c[i] = v[i];
                c[i].x += way[k][0] / s->target->scale;
                c[i].y += way[k][1] / s->target->scale;
                c[i].color = 0xff000000u;
            }
            raster_poly(s, c, n);
        }
        return;
    }
    texture *d = s->target;
    int cx0 = s->cx0 > 0 ? s->cx0 : 0, cy0 = s->cy0 > 0 ? s->cy0 : 0;
    int cx1 = s->cx1 < d->sw ? s->cx1 : d->sw, cy1 = s->cy1 < d->sh ? s->cy1 : d->sh;
    float ymin = v[0].y, ymax = v[0].y, xmin = v[0].x, xmax = v[0].x;
    for (int i = 0; i < n; i++) {
        if (!(fabsf(v[i].x) < 1e6f && fabsf(v[i].y) < 1e6f && fabsf(v[i].u) < 1e6f && fabsf(v[i].v) < 1e6f)) return;
        ymin = least(ymin, v[i].y);
        ymax = most(ymax, v[i].y);
        xmin = least(xmin, v[i].x);
        xmax = most(xmax, v[i].x);
    }
    int fast = s->kind, y0 = iceil(ymin - 0.5f), y1 = iceil(ymax - 0.5f);
    if (y0 < cy0) y0 = cy0;
    if (y1 > cy1) y1 = cy1;
    if (y0 >= y1 || xmin >= cx1 || xmax <= cx0) return; /* outside, or in the other half of a shared draw */
    float ax = v[1].x - v[0].x, ay = v[1].y - v[0].y, bx = v[2].x - v[0].x, by = v[2].y - v[0].y, det = ax * by - bx * ay;
    if (fabsf(det) < 1e-6f || cx0 >= cx1) return;
    /* screen-space gradients: u, v in texels, then four colour channels */
    float g[6][3], ks[2] = {s->tex ? (float)s->tex->w / s->tex->scale : 0, s->tex ? (float)s->tex->h / s->tex->scale : 0};
    int flat = 1;
    for (int i = 1; i < n; i++) flat &= v[i].color == v[0].color;
    for (int a = 0; a < (flat ? 2 : 6); a++) {
        float q[3];
        for (int i = 0; i < 3; i++) q[i] = a == 0 ? v[i].u * ks[0] : a == 1 ? v[i].v * ks[1] : (float)(v[i].color >> (a - 2) * 8 & 255);
        float p1 = q[1] - q[0], p2 = q[2] - q[0];
        g[a][0] = q[0];
        g[a][1] = (p1 * by - p2 * ay) / det;
        g[a][2] = (p2 * ax - p1 * bx) / det;
        if (a < 2) { g[a][1] = snap(g[a][1]); g[a][2] = snap(g[a][2]); }
    }
    int upright = is_upright(v, n);
    if (upright && flat && s->tex && g[0][1] == 1 && g[1][2] == 1 && g[0][2] == 0 && g[1][1] == 0) {
        int x0 = iceil(least(v[0].x, v[1].x) - 0.5f), x1 = iceil(most(v[0].x, v[1].x) - 0.5f);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        if (x0 >= x1 || y0 >= y1) return;
        int tu = ifloor(g[0][0] + x0 + 0.5f - v[0].x + 1e-3f), tv = ifloor(g[1][0] + y0 + 0.5f - v[0].y + 1e-3f);
        if (tu >= 0 && tv >= 0 && tu + x1 - x0 <= s->tex->sw && tv + y1 - y0 <= s->tex->sh) {
            blit(s, fast, x0, y0, x1, y1, tu, tv, v[0].color);
            return;
        }
    }
#ifdef __ARM_NEON
    if (n == 3 && !flat && fast == 2 && !s->lazy && s->tex && s->tex->map && !s->tex->px && y1 - y0 < 4096 && fabsf(g[0][1]) + fabsf(g[1][1]) < 64) {
        float far = 0;
        for (int i = 0; i < 3; i++) far = most(far, most(fabsf(v[i].u - v[0].u) * ks[0], fabsf(v[i].v - v[0].v) * ks[1]));
        if (far < 8000 && (s->wrap_u || fabsf(g[0][0]) < 8000) && (s->wrap_v || fabsf(g[1][0]) < 8000)) {
            shaded_triangle(s, v, g, cx0, cx1, y0, y1);
            return;
        }
    }
#endif
    struct { const vertex *a; float bottom, slope; } edge[4];
    for (int i = 0; i < n && !upright; i++) {
        const vertex *a = &v[i], *b = &v[(i + 1) % n];
        if (a->y > b->y) { const vertex *c = a; a = b; b = c; }
        edge[i].a = a;
        edge[i].bottom = b->y;
        edge[i].slope = slope_of(a, b);
    }
    /* Small turned sprites are mostly edges: they are read, faded and blended pixel by pixel, without a row in between. */
    uint32_t tint = v[0].color, fade = tint & 255;
    int direct = !upright && flat && s->tex && s->tex->map && fast == 2 && xmax - xmin < 40, at = -1;
    int grey = tint == fade * 0x1010101u, black = !(tint & 0xffffff);
    uint32_t seen = 0, shown = 0; /* art has few colours, and neighbours are often the same */
    int across = direct ? (s->tex->sw + T - 1) / T : 0, su = ifloor(g[0][1] * 65536 + 0.5f), sv = ifloor(g[1][1] * 65536 + 0.5f);
    const uint32_t *tile = NULL;
    uint32_t row[RUN];
    uint16_t column[RUN];
    int columns = 0, clear = 0;
    int kept_v = -1, row_fast = fast, repeat = upright && flat && s->tex && g[0][2] == 0 && g[1][1] == 0;
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f, xl = 1e9f, xr = -1e9f;
        if (upright) {
            xl = least(v[0].x, v[1].x);
            xr = most(v[0].x, v[1].x);
        } else for (int i = 0; i < n; i++) {
            if (!(edge[i].a->y <= yc && yc < edge[i].bottom)) continue;
            float x = along(edge[i].a, edge[i].slope, yc);
            xl = least(xl, x);
            xr = most(xr, x);
        }
        if (xl > xr) continue;
        int x0 = iceil(xl - 0.5f), x1 = iceil(xr - 0.5f);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        while (x0 < x1) {
            int len = x1 - x0 < RUN ? x1 - x0 : RUN;
            float fx = x0 + 0.5f - v[0].x, fy = yc - v[0].y;
            if (direct) {
                float fu = g[0][0] + g[0][1] * fx + g[0][2] * fy + 1e-3f, fv = g[1][0] + g[1][1] * fx + g[1][2] * fy + 1e-3f;
                if (fu >= 0 && fv >= 0 && fu < s->tex->sw && fv < s->tex->sh) {
                    int iu = (int)(fu * 65536), iv = (int)(fv * 65536), eu = iu + su * (len - 1), ev = iv + sv * (len - 1);
                    if (eu >= 0 && ev >= 0 && eu >> 16 < s->tex->sw && ev >> 16 < s->tex->sh && !((iu ^ eu) >> 22 | (iv ^ ev) >> 22)) {
                        int k = (iv >> 22) * across + (iu >> 22);
                        if (k != at) { tile = get_tile(s->tex, k, s->cache); at = k; }
                        uint32_t *to = d->px + (size_t)y * d->sw + x0;
                        if (tile) for (int i = 0; i < len; i++, iu += su, iv += sv) {
                            uint32_t c = tile[(iv >> 10 & 63 << 6) | (iu >> 16 & 63)];
                            if (!c) continue;
                            if (black) c = mul8(c >> 24, tint >> 24) << 24;
                            else if (!grey) {
                                if (c != seen) { seen = c; tint_row(&c, 1, tint); shown = c; }
                                c = shown;
                            } else if (fade != 255) c = scale_px(c, fade);
                            to[i] = c >> 24 == 255 ? c : add_px(scale_px(to[i], 255 - (c >> 24)), c);
                        }
                        break;
                    }
                }
                at = -1; /* the usual way may replace the tile */
            }
            if (repeat && len == x1 - x0) { /* enlarged art: the same source line serves several rows */
                int line = ifloor(g[1][0] + g[1][2] * fy + 1e-3f);
                if (line == kept_v && clear) break;
                if (line == kept_v && x0 >= 0) { put(s, row_fast, d->px + (size_t)y * d->sw + x0, row, len); break; }
                kept_v = line;
            } else kept_v = -1;
            clear = 0;
            /* a scaled sprite reads the same columns in every row */
            if (kept_v >= 0 && !columns) columns = scaled_columns(s, g[0][0] + g[0][1] * fx + g[0][2] * fy + 1e-3f, g[0][1], column, len) ? len : -1;
            if (kept_v >= 0 && columns == len) clear = !fetch_columns(s, kept_v, column, row, len) && fast == 2 && !s->lazy;
            else if (s->tex)
                /* the small bias keeps exact texel edges on the right side despite rounding */
                fetch_row(s, g[0][0] + g[0][1] * fx + g[0][2] * fy + 1e-3f, g[1][0] + g[1][1] * fx + g[1][2] * fy + 1e-3f,
                          g[0][1], g[1][1], row, len);
            if (clear) break; /* nothing in this line */
            if (flat && s->tex) tint_row(row, len, v[0].color);
            else if (flat) fill_row(row, v[0].color, len);
            else if (!s->tex) gradient_row(row, len, g, fx, fy);
            else {
                uint32_t shade[RUN];
                gradient_row(shade, len, g, fx, fy);
                multiply_row(row, shade, len);
            }
            if ((kept_v >= 0 || s->lazy) && fast == 2) { /* a solid line needs no blending */
                uint32_t all = 0xffffffffu;
                for (int i = 0; i < len; i++) all &= row[i];
                row_fast = all >> 24 == 255 ? 1 : 2;
                put(s, row_fast, d->px + (size_t)y * d->sw + x0, row, len);
                if (kept_v >= 0) break;
                x0 += len;
                continue;
            }
            put(s, fast, d->px + (size_t)y * d->sw + x0, row, len);
            x0 += len;
        }
    }
}

static int is_upright(const vertex *v, int n) {
    return n == 4 && fabsf(v[0].y - v[1].y) < 1e-3f && fabsf(v[2].y - v[3].y) < 1e-3f && fabsf(v[0].x - v[3].x) < 1e-3f && fabsf(v[1].x - v[2].x) < 1e-3f;
}

int raster_covers(const draw_state *s, const vertex *v, int n, int r0, int r1) {
    int w = s->target->sw;
    return is_upright(v, n) && s->cx0 <= 0 && s->cy0 <= r0 && s->cx1 >= w && s->cy1 >= r1 &&
           iceil(least(v[0].x, v[1].x) - 0.5f) <= 0 && iceil(most(v[0].x, v[1].x) - 0.5f) >= w &&
           iceil(least(v[0].y, v[2].y) - 0.5f) <= r0 && iceil(most(v[0].y, v[2].y) - 0.5f) >= r1;
}

int raster_copies(const draw_state *s, const vertex *v, int cleared) {
    const texture *t = s->tex, *d = s->target;
    if (!t || !t->drawn || !t->px || t->sw != d->sw || t->sh != d->sh || t->w != d->w || t->h != d->h || t->w % t->scale || t->h % t->scale) return 0;
    if (s->mask != 0xffffffffu || !(s->kind == 1 || (cleared && (s->kind == 2 || s->kind == 4)))) return 0;
    for (int i = 0; i < 4; i++) {
        int right = i == 1 || i == 2, low = i > 1;
        if (v[i].color != 0xffffffffu || fabsf(v[i].x - right * d->sw) > 1e-3f || fabsf(v[i].y - low * d->sh) > 1e-3f ||
            fabsf(v[i].u - right) > 1e-6f || fabsf(v[i].v - low) > 1e-6f) return 0;
    }
    return 1;
}

void raster_fill_depth(const draw_state *s, const vertex *v, int n, float z) {
    texture *d = s->target;
    int cx0 = s->cx0 > 0 ? s->cx0 : 0, cy0 = s->cy0 > 0 ? s->cy0 : 0, upright = is_upright(v, n);
    int cx1 = s->cx1 < d->sw ? s->cx1 : d->sw, cy1 = s->cy1 < d->sh ? s->cy1 : d->sh;
    float ymin = v[0].y, ymax = v[0].y;
    for (int i = 0; i < n; i++) {
        if (!(fabsf(v[i].x) < 1e6f && fabsf(v[i].y) < 1e6f)) return;
        ymin = least(ymin, v[i].y);
        ymax = most(ymax, v[i].y);
    }
    int y0 = iceil(ymin - 0.5f), y1 = iceil(ymax - 0.5f);
    if (y0 < cy0) y0 = cy0;
    if (y1 > cy1) y1 = cy1;
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f, xl = 1e9f, xr = -1e9f;
        if (upright) {
            xl = least(v[0].x, v[1].x);
            xr = most(v[0].x, v[1].x);
        } else for (int i = 0; i < n; i++) {
            const vertex *a = &v[i], *b = &v[(i + 1) % n];
            if (a->y > b->y) { const vertex *c = a; a = b; b = c; }
            if (!(a->y <= yc && yc < b->y)) continue;
            float x = along(a, slope_of(a, b), yc);
            xl = least(xl, x);
            xr = most(xr, x);
        }
        if (xl > xr) continue;
        int x0 = iceil(xl - 0.5f), x1 = iceil(xr - 0.5f);
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        for (float *p = s->depth + (size_t)y * d->sw; x0 < x1; x0++) p[x0] = z;
    }
}

/* ---- triangles in space ---- */
static inline int depth_ok(int func, float z, float old) {
    switch (func) {
    case 0: return 1;
    case 1: return 0;
    case 2: return z < old;
    case 3: return z <= old;
    case 4: return z == old;
    case 5: return z >= old;
    case 6: return z > old;
    default: return z != old;
    }
}

void raster_tri3(const draw_state *s, const vertex *v) {
    enum { STEP = 8 };
    texture *d = s->target, *t = s->tex;
    int cx0 = s->cx0 > 0 ? s->cx0 : 0, cy0 = s->cy0 > 0 ? s->cy0 : 0;
    int cx1 = s->cx1 < d->sw ? s->cx1 : d->sw, cy1 = s->cy1 < d->sh ? s->cy1 : d->sh;
    for (int i = 0; i < 3; i++) if (!(fabsf(v[i].x) < 1e6f && fabsf(v[i].y) < 1e6f)) return;
    float ax = v[1].x - v[0].x, ay = v[1].y - v[0].y, bx = v[2].x - v[0].x, by = v[2].y - v[0].y, det = ax * by - bx * ay;
    if (fabsf(det) < 1e-6f || cx0 >= cx1) return;
    int y0 = iceil(least(v[0].y, least(v[1].y, v[2].y)) - 0.5f), y1 = iceil(most(v[0].y, most(v[1].y, v[2].y)) - 0.5f);
    if (y0 < cy0) y0 = cy0;
    if (y1 > cy1) y1 = cy1;
    /* most triangles of a distant model cover no pixel centre, or lie in the other half of a shared draw */
    if (y0 >= y1 || iceil(least(v[0].x, least(v[1].x, v[2].x)) - 0.5f) >= iceil(most(v[0].x, most(v[1].x, v[2].x)) - 0.5f)) return;
    int flat = v[0].color == v[1].color && v[0].color == v[2].color, fast = s->kind;
    /* A distant surface skips over most texels, and nearly every read then misses the CPU's cache: use a smaller copy. */
    int sw = t ? t->sw : 0, sh = t ? t->sh : 0, level = 0;
    const uint32_t *texels = t ? t->px : NULL;
    if (t && t->mip[0] && (fabsf(v[0].iw - v[1].iw) > 1e-6f || fabsf(v[0].iw - v[2].iw) > 1e-6f)) {
        float per_pixel = fabsf(((v[1].u - v[0].u) * (v[2].v - v[0].v) - (v[2].u - v[0].u) * (v[1].v - v[0].v)) * sw * sh / det);
        level = per_pixel > 8 ? 2 : per_pixel > 2 ? 1 : 0;
        if (level) texels = t->mip[level - 1];
        sw >>= level;
        sh >>= level;
    }
    float inv = 1 / det, g[8][3]; /* z, 1/w, u/w, v/w, colour */
    float ku = t ? (float)t->w / t->scale / (1 << level) : 0, kv = t ? (float)t->h / t->scale / (1 << level) : 0;
    for (int a = 0; a < (flat ? 4 : 8); a++) {
        float q[3];
        for (int i = 0; i < 3; i++)
            q[i] = a == 0 ? v[i].z : a == 1 ? v[i].iw : a == 2 ? v[i].u * v[i].iw * ku : a == 3 ? v[i].v * v[i].iw * kv
                 : (float)(v[i].color >> (a - 4) * 8 & 255);
        g[a][0] = q[0];
        g[a][1] = ((q[1] - q[0]) * by - (q[2] - q[0]) * ay) * inv;
        g[a][2] = ((q[2] - q[0]) * ax - (q[1] - q[0]) * bx) * inv;
    }
    int tw = t ? (t->sw + T - 1) / T : 0;
    /* sizes that are powers of two repeat with a mask */
    int mu = s->wrap_u && !(sw & (sw - 1)) ? sw - 1 : 0, mv = s->wrap_v && !(sh & (sh - 1)) ? sh - 1 : 0;
    const vertex *ea[3], *eb[3]; /* edges, top end first */
    float slope[3];
    for (int i = 0; i < 3; i++) {
        ea[i] = &v[i];
        eb[i] = &v[(i + 1) % 3];
        if (ea[i]->y > eb[i]->y) { const vertex *c = ea[i]; ea[i] = eb[i]; eb[i] = c; }
        slope[i] = slope_of(ea[i], eb[i]);
    }
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f, xl = 1e9f, xr = -1e9f;
        for (int i = 0; i < 3; i++) {
            if (!(ea[i]->y <= yc && yc < eb[i]->y)) continue;
            float x = along(ea[i], slope[i], yc);
            xl = least(xl, x);
            xr = most(xr, x);
        }
        if (xl > xr) continue;
        int x0 = iceil(xl - 0.5f), x1 = iceil(xr - 0.5f), last = -1, ready = 0;
        float ua = 0, va = 0;
        if (x0 < cx0) x0 = cx0;
        if (x1 > cx1) x1 = cx1;
        const uint32_t *p = NULL;
        float fy = yc - v[0].y;
        for (int x = x0; x < x1; x += STEP) {
            int len = x1 - x < STEP ? x1 - x : STEP, any = 0;
            uint32_t *dst = d->px + (size_t)y * d->sw + x, src[STEP], out[STEP];
            float *zb = s->depth ? s->depth + (size_t)y * d->sw + x : NULL, fx = x + 0.5f - v[0].x;
            uint8_t pass[STEP];
            float z = g[0][0] + g[0][1] * fx + g[0][2] * fy;
            for (int i = 0; i < len; i++, z += g[0][1]) {
                pass[i] = !zb || depth_ok(s->zfunc, z, zb[i]);
                any |= pass[i];
                if (zb && pass[i] && s->zwrite) zb[i] = z;
            }
            if (!any) { ready = 0; continue; }
            if (t) {
                float fe = fx + STEP;
                if (!ready) {
                    float w0 = 1 / (g[1][0] + g[1][1] * fx + g[1][2] * fy);
                    ua = (g[2][0] + g[2][1] * fx + g[2][2] * fy) * w0;
                    va = (g[3][0] + g[3][1] * fx + g[3][2] * fy) * w0;
                }
                float ie = g[1][0] + g[1][1] * fe + g[1][2] * fy, du = 0, dv = 0, ub = ua, vb = va;
                ready = ie > 1e-6f;
                if (ready) { /* straight line between two exact points eight pixels apart */
                    float w1 = 1 / ie;
                    ub = (g[2][0] + g[2][1] * fe + g[2][2] * fy) * w1;
                    vb = (g[3][0] + g[3][1] * fe + g[3][2] * fy) * w1;
                    du = (ub - ua) * (1.0f / STEP);
                    dv = (vb - va) * (1.0f / STEP);
                }
                int ok = fabsf(ua) < 32000 && fabsf(va) < 32000 && fabsf(ub) < 32000 && fabsf(vb) < 32000;
                int fu = ok ? ifloor(ua * 65536) : 0, fv = ok ? ifloor(va * 65536) : 0, su = ok ? (int)(du * 65536) : 0, sv = ok ? (int)(dv * 65536) : 0;
                ua = ub;
                va = vb;
                for (int i = 0; i < len; i++, fu += su, fv += sv) {
                    if (!pass[i] || !ok) { src[i] = 0; continue; }
                    int tx = mu ? fu >> 16 & mu : wrap_i(fu >> 16, sw, s->wrap_u), ty = mv ? fv >> 16 & mv : wrap_i(fv >> 16, sh, s->wrap_v);
                    if (texels) { src[i] = texels[(size_t)ty * sw + tx]; continue; }
                    int k = (ty >> 6) * tw + (tx >> 6);
                    if (k != last) { p = get_tile(t, k, s->cache); last = k; }
                    src[i] = p ? p[(ty & 63) << 6 | (tx & 63)] : 0;
                }
            } else
                for (int i = 0; i < len; i++) src[i] = 0xffffffffu;
            uint32_t c = v[0].color;
            if (!flat) {
                c = 0;
                for (int a = 0; a < 4; a++) {
                    float q = g[a + 4][0] + g[a + 4][1] * (fx + len * 0.5f) + g[a + 4][2] * fy + 0.5f;
                    c |= (uint32_t)(q < 0 ? 0 : q > 255 ? 255 : q) << a * 8;
                }
            }
            tint_row(src, len, c);
            uint32_t solid = 0xffffffffu, *from = src;
            for (int i = 0; i < len; i++) if (pass[i]) solid &= src[i];
            if (fast != 1 && !(fast == 2 && solid >> 24 == 255)) {
                memcpy(out, dst, (size_t)len * 4);
                compose(s, fast, out, src, len);
                from = out;
            }
            for (int i = 0; i < len; i++) if (pass[i]) dst[i] = from[i];
        }
    }
}
