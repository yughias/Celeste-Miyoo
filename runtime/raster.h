/* Software rasteriser. Pixels are R,G,B,A bytes (0xAABBGGRR), premultiplied, as XNA's Color. */
#ifndef RASTER_H
#define RASTER_H
#include <stddef.h>
#include <stdint.h>

/* The Cortex-A7 has no instruction for these, so libm's versions would be function calls. */
static inline float least(float a, float b) { return a < b ? a : b; }
static inline float most(float a, float b) { return a > b ? a : b; }

/* A piece of another texture, up to 8x8 pixels, and its place inside an 8x8 square. w is 0 for an empty square. */
typedef struct { int16_t x, y; uint8_t w, h, dx, dy; } cell;

typedef struct texture {
    int w, h, scale;          /* logical size; stored size is ceil(size / scale) */
    int sw, sh;
    uint32_t *px;             /* own pixels, or NULL when backed by a converted file */
    const uint8_t *map;       /* memory-mapped .mtx file */
    size_t map_len;
    int *slot, tiles;         /* slot per tile, for each of the tile caches in turn */
    uint32_t *mip[2];         /* half and quarter size copies for distant 3D surfaces, or NULL */
    uint8_t *asked;           /* per tile of a file: the thread that reads from the card has been asked for it */
    int cached;               /* has been in the tile cache */
    int blank;                /* own pixels are all zero; maintained by the renderer */
    int bounded, part[4];     /* bounded: own pixels outside this part (x0, y0, x1, y1) are all zero; as above */
    int pending;              /* cleared to `fill`, but the pixels are not written yet; render thread only, as is `users` */
    uint32_t fill;
    int *users;               /* how many textures share these pixels, or NULL for one */
    unsigned seq;             /* last queued job that uses it */
    int drawn, solid;         /* a render target; one that holds a 3D scene */
    unsigned scene;           /* last 3D picture that uses it */
    int grid;                 /* put together from pieces of another texture; the four below belong to the render thread */
    cell *cells;
    uint8_t *filled;          /* per tile: has any piece */
    struct texture *from, *next_grid;
    int sourced;              /* some grid takes pieces from it */
    unsigned cleared, cleared_before; /* 1 + the last two frames in which it was cleared; maintained by the renderer */
} texture;

/* A sprite in this colour stands for four black ones, each moved by one pixel: up, down, left and right. */
#define RASTER_OUTLINE 0xff010203u
/* x, y in stored target pixels; u, v from 0 to 1. z (0 near, 1 far) and iw (1 / w) only matter in raster_tri3. */
typedef struct { float x, y, u, v; uint32_t color; float z, iw; } vertex;

typedef struct {
    texture *target, *tex;    /* tex may be NULL: vertex colour only */
    int cx0, cy0, cx1, cy1;   /* clip rectangle, end exclusive */
    int wrap_u, wrap_v;
    int src, dst, func, asrc, adst, afunc; /* XNA Blend and BlendFunction values */
    float *depth;             /* one value per stored target pixel, or NULL */
    int zfunc, zwrite;        /* XNA CompareFunction */
    int cache;                /* tile cache to use: two threads may draw at once with different ones */
    uint32_t mask, factor;    /* colour write mask as a pixel mask; constant blend colour */
    int kind;                 /* the two below are filled in by raster_prepare */
    uint32_t keep;
    int lazy;                 /* the shape covers the whole target, whose rows must first be set to `under` */
    uint32_t under;
} draw_state;

enum { CACHES = 2 };
int raster_init(size_t cache_bytes); /* size of each cache */
void raster_next_frame(void); /* the tile caches choose what to replace by what this frame and the last one used */
/* A thread that reads art from the card. raster_patience: how many ms of a frame drawing with this cache may wait for it, at
 * most 1000, before tiles are left out until they arrive. Only for pictures that are drawn again in the next frame. 0: no limit. */
void raster_start_reader(void);
void raster_stop_reader(void);
void raster_patience(int cache, int ms);
texture *texture_new(int w, int h, int scale);
texture *texture_map(const char *path);
void texture_free(texture *t);
/* Turn an empty texture into a grid of pieces of `from`, one per 8x8 square, row by row. Takes over `cells`. */
int texture_set_grid(texture *t, texture *from, cell *cells);
/* Make the smaller copies of a file-backed texture whose sides are powers of two up to 1024. */
void texture_mips(texture *t);
uint32_t texture_get(texture *t, int sx, int sy); /* stored coordinates, must be inside */
/* A target whose clear is still pending gets its pixels; one that shares pixels gets its own, with or without the old picture. */
void texture_settle(texture *t);
void texture_own(texture *t, int keep);
void texture_share(texture *t, texture *from); /* both of one size: t now shows from's picture, without copying it */
void texture_drop_spares(void);
/* Once the blend state is set */
void raster_prepare(draw_state *s);
/* Whether this rectangle over the whole target leaves an exact copy of its texture there. cleared: the target is all zero. */
int raster_copies(const draw_state *s, const vertex *v, int cleared);
/* Convex polygon of 3 or 4 vertices in order. Attributes must be affine across it. */
void raster_poly(const draw_state *s, const vertex *v, int n);
/* Triangle in front of the camera, with perspective-correct texturing and optional depth test. */
void raster_tri3(const draw_state *s, const vertex *v);
/* Whether the polygon is a rectangle over all of rows r0 to r1 of the target */
int raster_covers(const draw_state *s, const vertex *v, int n, int r0, int r1);
/* Write one depth value over the pixels raster_poly would draw. */
void raster_fill_depth(const draw_state *s, const vertex *v, int n, float z);
/* used: counted once per frame, and again for each load; late: left out at first; absent: every time one was left out */
extern unsigned raster_tile_loads, raster_tiles_used, raster_tiles_late, raster_tiles_absent;
#endif
