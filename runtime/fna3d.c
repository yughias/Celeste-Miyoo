/* A software implementation of the FNA3D C interface for devices without a GPU.
 *
 * Supported: 2D and 3D drawing with depth, blending, scissor and render targets.
 * Not yet: linear filtering and the per-effect pixel shaders. Every effect draws its first texture times the
 * vertex colour. Anything skipped is counted and reported at exit.
 *
 * Calls from the game only record jobs. A render thread carries them out in order on the second CPU core, at most one
 * frame behind. Functions that read or replace something first wait for the jobs that use it. A thread that waits
 * draws the lower half of the picture meanwhile, so both cores share the work.
 *
 * The 3D scene behind the menus takes longer than a frame. It is drawn in pieces between frames into a hidden copy and
 * shown once complete, while everything else is drawn every frame. See "3D pictures" below.
 *
 * Environment: FNA3D_FB=0 disables the screen, FNA3D_DUMP=file.ppm writes each finished frame there,
 * FNA3D_FPS=0 hides the frame counter in the black bar,
 * FNA3D_THREAD=0 draws at once on the calling thread, FNA3D_FLAT=0 sends every depth-tested draw down the 3D path,
 * FNA3D_SPLIT=0 draws the 3D scene completely in every frame.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "raster.h"
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#define API __attribute__((visibility("default")))
enum { OUT_W = 640, OUT_H = 360, SLOTS = 16, VSLOTS = 4 };

typedef struct { int32_t w, h, format, samples; void *window; uint8_t fullscreen; int32_t depth, interval, orientation, usage; } present_params;
typedef struct { int32_t x, y, w, h; } rect;
typedef struct { int32_t x, y, w, h; float zmin, zmax; } viewport;
typedef struct { int32_t src, dst, func, asrc, adst, afunc, mask[4]; uint8_t factor[4]; int32_t samples; } blend_state;
typedef struct { int32_t fill, cull; float bias, slope; uint8_t scissor, msaa; } raster_state;
typedef struct { int32_t filter, u, v, w; float bias; int32_t aniso, maxmip; } sampler_state;
typedef struct { int32_t offset, format, usage, index; } vertex_element;
typedef struct { uint8_t *data; int32_t size, dyn, writes; unsigned seq, scene; } buffer;
typedef struct { buffer *vb; int32_t stride, count; vertex_element *elements; int32_t offset, freq; } vertex_binding;
typedef struct { uint8_t type; int32_t data1, data2, levels, samples; texture *tex; void *color; } target_binding;

/* MojoShader effect layout, as FNA reads it */
typedef struct { int32_t cls, type; uint32_t rows, cols, elements, members; void *member; } sym_type;
typedef struct { char *name, *semantic; sym_type type; uint32_t count; void *values; } fx_value;
typedef struct { fx_value v; uint32_t annotations; void *annotation; } fx_param;
typedef struct { char *name; uint32_t states; void *state; uint32_t annotations; void *annotation; } fx_pass;
typedef struct { char *name; uint32_t passes; fx_pass *pass; uint32_t annotations; void *annotation; } fx_technique;
typedef struct { int32_t errors; void *error; int32_t params; fx_param *param; int32_t techniques; fx_technique *technique; int32_t objects; void *object; } fx_data;
/* All values lie in lo..hi. While uniform is set they all equal lo and z is out of date. */
typedef struct { int n, cap, uniform; float lo, hi, *z; } depth_buffer;
typedef struct effect { fx_data d; uint8_t *code; uint32_t len; const fx_technique *current; uint32_t pass; } effect;
typedef struct image { struct image *next; char path[1024]; int w, h; } image;

typedef void (*log_fn)(const char *);
static struct {
    pthread_mutex_t lock;
    present_params pp;
    texture *back, *target, *last_rt, *tex[SLOTS];
    depth_buffer back_depth, *zb;
    int ztest, zwrite, zfunc;
    pthread_t presenter;
    pthread_mutex_t show_lock;
    pthread_cond_t show_cond;
    texture *front;           /* finished frame owned by the presenter while showing is set */
    int showing, presenting;
    sampler_state samp[SLOTS];
    viewport vp;
    rect scissor;
    blend_state blend;
    raster_state rs;
    vertex_binding vb[VSLOTS];
    int nvb;
    int32_t samples, stencil;
    effect *fx, *vs;          /* vs: last effect with a transform; pixel-only effects reuse it, as on a GPU */
    image *images;
    unsigned skipped, shared, depth_draws, bad_draws, bad_calls, frames, polys;
    int no_flat, no_fps;
    uint8_t *fb;
    size_t fb_len;
    int fd, page;
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    log_fn info, warn, err;
} G = {.fd = -1};

/* Work recorded for the render thread */
typedef struct { const uint8_t *pos, *uv, *color; int pos_n, stride[3], from[3], uv_n, color_float, first, limit; } inputs;
enum { DRAW, CLEAR, SWAP, SET_GRID, FREE_TEXTURE, FREE_DEPTH, FREE_BUFFER, SCENE_END, SCENE_RUN, QUIT };
typedef struct {
    int kind, scene;          /* scene: part of a 3D picture */
    size_t ring_end;          /* vertex memory before this point is free once the job is done */
    void *heap, *ptr;
    texture *target, *tex;
    depth_buffer *zb;
    viewport vp;
    rect scissor;
    blend_state blend;
    int scissor_on, cull, wrap_u, wrap_v, ztest, zwrite, zfunc;
    int type, first, prims, wide, has_matrix, options;
    const uint8_t *index;
    inputs in;
    float matrix[16], depth;
    uint32_t color;
    char fx[16];
    double game_ms, wait_ms, cpu_ms;
    int where, left;          /* of a finished frame: see Miyoo_Note */
    int calm;                 /* the player does not steer the character */
} job;
/* A draw, or one half of it: the rows from r0 to r1 of the target, with a private view of the depth buffer */
typedef struct {
    const job *j;
    int r0, r1, cache, nothing, lazy;
    uint32_t under;           /* with lazy: what the clear before this draw left to do */
    const vertex *quad;       /* the whole draw is this rectangle over all of the target */
    depth_buffer *zb, own;
    unsigned polys, bad;
    int thin;                 /* the texture's empty parts leave the target as it is */
    int patience;             /* ms to wait for art from the card, or 0 for as long as it takes */
    int whole;                /* out: anything may have been drawn; if 0, only what lies inside the box */
    float box[4];
} band;
enum { JOBS = 512, RING = 1 << 20, NO_HELP = 0, OFFERED, TAKEN, HELPED };
static struct {
    pthread_mutex_t m;
    pthread_cond_t work, done, joined;
    band *help;               /* work a waiting thread may take */
    int help_state, waiting;
    pthread_t thread;
    int on;
    job jobs[JOBS];
    unsigned head, tail;      /* jobs recorded and finished so far */
    uint8_t *ring;
    size_t ring_head, ring_tail;
    unsigned last_swap;
    double waited, resumed;   /* time the game spent waiting; when it last got control back */
    double cpu, helped_cpu;   /* processor time of the game thread at the last swap, and what it spent on drawing since */
    int where, left, steered; /* what the game said about the frame it is making */
} Q;

/* Timing, reported every REPORT frames to show where the time goes */
enum { REPORT = 300, SCENE_MS = 12 };
static struct { double draw, clear, show, game, wait, last, frame_max; unsigned frames, polys, draws, tiles, tiles_used, tiles_late, slow, shared, scenes, left, holes; } S;
static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static double cpu_ms(void) { /* of the calling thread */
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
/* Draws grouped by kind, so the log can name the most expensive ones */
enum { COSTS = 48 };
typedef struct { int key[7], n; char fx[16]; double ms; } cost;
static cost costs[COSTS];
static void report_costs(double frames) {
    for (int k = 0; k < 9; k++) {
        cost *top = &costs[0];
        for (int i = 1; i < COSTS; i++) if (costs[i].ms > top->ms) top = &costs[i];
        if (top->ms / frames < 0.3) break;
        fprintf(stderr, "    %.1f ms: %.1f draws, texture %dx%d to %dx%d, blend %d/%d, depth %d, %s\n", top->ms / frames, top->n / frames,
                top->key[2], top->key[3], top->key[0], top->key[1], top->key[4], top->key[5], top->key[6], top->fx);
        top->ms = 0;
    }
    memset(costs, 0, sizeof costs);
}
static struct { long reads; size_t kb, lost, back; } K;
static long proc_value(const char *file, const char *name) {
    char line[128];
    long v = 0;
    size_t n = strlen(name);
    FILE *f = fopen(file, "r");
    while (f && fgets(line, sizeof line, f)) if (!strncmp(line, name, n)) { sscanf(line + n, "%ld", &v); break; }
    if (f) fclose(f);
    return v;
}
static long free_mb(void) { return proc_value("/proc/meminfo", "MemAvailable:") / 1024; }
/* Linux moves the game's own memory to the card when it runs short, and leaves it there even once there is room again.
 * Fetch it back in small steps, so that the game does not have to stop for it. Reading through /proc is safe for memory
 * that the game releases at the same moment. */
static void fetch_swapped(void) {
    enum { ROOM_MB = 15, STEP = 32, MOST = 2048 }; /* pages: 128 KB per step, 8 MB per round */
    if (proc_value("/proc/self/status", "VmSwap:") < 256 || free_mb() < ROOM_MB) return;
    int mem = open("/proc/self/mem", O_RDONLY | O_CLOEXEC), info = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int got = 0;
    while (f && mem >= 0 && info >= 0 && got < MOST && fgets(line, sizeof line, f)) {
        unsigned long from, to;
        char mode[5];
        if (sscanf(line, "%lx-%lx %4s", &from, &to, mode) != 3 || mode[0] != 'r' || mode[1] != 'w' || mode[3] != 'p' || strstr(line, "/dev/")) continue;
        while (from < to && got < MOST) {
            uint64_t page[256];
            size_t n = (to - from) / 4096;
            if (n > 256) n = 256;
            ssize_t len = pread(info, page, n * 8, (off_t)from / 4096 * 8);
            if (len <= 0) break;
            for (size_t i = 0; i < (size_t)len / 8 && got < MOST; i++) {
                char c;
                if (!(page[i] >> 62 & 1)) continue; /* not in swap */
                if (pread(mem, &c, 1, (off_t)from + (off_t)i * 4096) == 1 && ++got % STEP == 0) {
                    usleep(10000);
                    if (free_mb() < ROOM_MB) goto out;
                }
            }
            from += (size_t)len / 8 * 4096;
        }
    }
out:
    if (f) fclose(f);
    if (mem >= 0) close(mem);
    if (info >= 0) close(info);
    __atomic_fetch_add(&K.back, (size_t)got * 4, __ATOMIC_RELAXED);
}

/* The game's code is far larger than what it uses, and memory is so short that Linux drops parts of it and reads them
 * back from the slow card in the middle of play. Locking it in memory was tried and is worse: something else then has to
 * go to the card. So this only counts, for the log, how much code is in memory and how much of it was dropped again. */
enum { FILES = 48, SPARE_MB = 15, LOADED = 600 /* frames: loading takes about 480 */ };
static void count_code(size_t *here, size_t *lost) {
    static struct { unsigned long node; unsigned pages; uint8_t *used; } file[FILES];
    static int files;
    FILE *maps = fopen("/proc/self/maps", "r");
    int info = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    char line[512];
    *here = *lost = 0;
    while (maps && info >= 0 && fgets(line, sizeof line, maps)) {
        unsigned long from, to, offset, node;
        char mode[5];
        if (sscanf(line, "%lx-%lx %4s %lx %*s %lu", &from, &to, mode, &offset, &node) != 5 || !node || mode[0] != 'r' || mode[1] == 'w') continue;
        if (!strstr(line, ".so") && !strstr(line, ".dll") && !strstr(line, ".exe") && !strstr(line, "mono-sgen")) continue;
        unsigned first = offset / 4096, n = (to - from) / 4096;
        int k = 0;
        while (k < files && file[k].node != node) k++;
        if (k == FILES || first + n > 1 << 16) continue;
        if (k == files) { file[files].node = node; file[files].pages = 0; file[files++].used = NULL; }
        if (first + n > file[k].pages) {
            uint8_t *more = realloc(file[k].used, first + n);
            if (!more) continue;
            memset(more + file[k].pages, 0, first + n - file[k].pages);
            file[k].used = more;
            file[k].pages = first + n;
        }
        for (unsigned i = 0; i < n;) {
            uint64_t page[256];
            unsigned part = n - i < 256 ? n - i : 256;
            ssize_t len = pread(info, page, part * 8, (off_t)(from / 4096 + i) * 8);
            if (len < 8) break;
            for (unsigned q = 0; q < (size_t)len / 8; q++) {
                int now = page[q] >> 63 & 1;
                *here += now;
                *lost += !now && file[k].used[first + i + q];
                file[k].used[first + i + q] |= now;
            }
            i += len / 8;
        }
    }
    if (maps) fclose(maps);
    if (info >= 0) close(info);
}
/* Ask for a file to be read in the background, as long as there is room. Linux may drop it again at any time. */
static void read_ahead(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && !fstat(fd, &st))
        for (off_t at = 0; at < st.st_size && free_mb() >= SPARE_MB; at += 256 << 10) {
            for (int k = 0; k < 4; k++) posix_fadvise(fd, at + (k << 15), 32 << 10, POSIX_FADV_WILLNEED); /* start.sh limits one request to 32 KB */
            usleep(50000);
        }
    if (fd >= 0) close(fd);
}
/* What takes up memory, for the log: kind of memory, in memory, swapped out */
static void report_memory(void) {
    enum { KINDS = 60 };
    static struct { char name[40]; long here, out; } kind[KINDS];
    FILE *f = fopen("/proc/self/smaps", "r");
    char line[512];
    int n = 0, k = -1;
    memset(kind, 0, sizeof kind);
    while (f && fgets(line, sizeof line, f)) {
        unsigned long from, to;
        char mode[5], path[256] = "";
        long v;
        if (sscanf(line, "%lx-%lx %4s %*s %*s %*s %255[^\n]", &from, &to, mode, path) >= 3) {
            char name[40], *file = strrchr(path, '/');
            snprintf(name, sizeof name, "%.33s%s", strstr(path, ".mtx") ? "(art)" : file ? file + 1 : *path ? path : to - from >= 1 << 20 ? "(large)" : "(small)", file && mode[1] == 'w' ? " data" : "");
            if (n == KINDS - 1) strcpy(kind[n++].name, "(other)"); /* the last one takes what is left */
            for (k = 0; k < n && strcmp(kind[k].name, name); k++) {}
            if (k == n && n == KINDS) k = KINDS - 1;
            if (k == n) strcpy(kind[n++].name, name);
        } else if (k >= 0 && sscanf(line, "Rss: %ld", &v) == 1) kind[k].here += v;
        else if (k >= 0 && sscanf(line, "Swap: %ld", &v) == 1) kind[k].out += v;
    }
    if (f) fclose(f);
    char text[1024];
    size_t used = 0;
    for (int i = 0; i < 14; i++) {
        int top = 0;
        for (int j = 1; j < n; j++) if (kind[j].here + kind[j].out > kind[top].here + kind[top].out) top = j;
        if (kind[top].here + kind[top].out < 256) break;
        used += (size_t)snprintf(text + used, sizeof text - used, "%s %s %ld+%ld", i ? "," : "", kind[top].name, kind[top].here, kind[top].out);
        kind[top].here = kind[top].out = 0;
    }
    if (used) fprintf(stderr, "MEMORY in KB, here+swapped:%s\n", text);
}
static _Atomic int warm_quit;
static _Atomic unsigned frames_done;
static void *keep_warm(void *arg) {
    (void)arg;
    setpriority(PRIO_PROCESS, (int)syscall(SYS_gettid), 10);
    for (unsigned round = 0, ready = 0; !warm_quit; round++) {
        struct rusage a, b;
        getrusage(RUSAGE_THREAD, &a);
        if (!ready && frames_done >= LOADED) {
            ready = 1;
            read_ahead("Celeste.exe.so");
            read_ahead("FNA.dll.so");
        }
        if (ready && round % 8 == 0) {
            size_t here, lost;
            count_code(&here, &lost);
            __atomic_store_n(&K.kb, here * 4, __ATOMIC_RELAXED);
            __atomic_store_n(&K.lost, lost * 4, __ATOMIC_RELAXED);
        }
        if (ready && round % 64 == 32) report_memory();
        fetch_swapped();
        getrusage(RUSAGE_THREAD, &b);
        __atomic_fetch_add(&K.reads, b.ru_majflt - a.ru_majflt, __ATOMIC_RELAXED);
        sleep(1);
    }
    return NULL;
}
/* Data moved from and to the card so far, in KB */
static void card_kb(long *in, long *out) {
    static int fd = -2;
    unsigned long long v[7] = {0};
    char line[256];
    if (fd == -2) fd = open("/sys/block/mmcblk0/stat", O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? pread(fd, line, sizeof line - 1, 0) : 0;
    line[n > 0 ? n : 0] = 0;
    sscanf(line, "%llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6);
    *in = (long)(v[2] / 2);
    *out = (long)(v[6] / 2);
}
static _Atomic int after_slow; /* the last frame took too long, but was not a stop */
static _Atomic int making;     /* the game is making the objects of a room */
static void report_frame(double show_start, const job *j) {
    double now = now_ms(), frame = S.last ? now - S.last : 0;
    static double total;
    S.show += now - show_start;
    S.game += j->game_ms;
    S.wait += j->wait_ms;
    S.left += j->left;
    S.last = now;
    total += frame;
    if (frame > S.frame_max) S.frame_max = frame;
    if (frame > 36) S.slow++;
    after_slow = frame > 30 && frame < 80;
    static double draw_before;
    static unsigned tiles_before, late_before, absent_before, lines;
    static long faults_before, in_before, out_before, swap_before;
    struct rusage use;
    getrusage(RUSAGE_SELF, &use);
    long reads = use.ru_majflt - __atomic_load_n(&K.reads, __ATOMIC_RELAXED);
    long in, out;
    card_kb(&in, &out);
    if (frame > 80 && lines < 400) {
        lines++;
        long swap = proc_value("/proc/self/status", "VmSwap:");
        static const char *const names[8] = {"menu or loading", "play", "room change", "cutscene", "pause", "no player", "not steered", "just arrived"};
        fprintf(stderr, "SLOW frame %u (%s%s): %.0f ms | game %.0f (computing %.0f), waiting or helping %.0f | draw %.0f | tile loads %u, disk reads %ld, art late %u | card: read %ld KB, wrote %ld KB | "
                "swapped %ld KB (%+ld since the last slow frame), %ld MB free\n", G.frames, names[j->where & 7], j->where & 8 ? ", room made" : "", frame, j->game_ms, j->cpu_ms, j->wait_ms, S.draw - draw_before,
                raster_tile_loads - tiles_before, reads - faults_before, raster_tiles_late - late_before, in - in_before, out - out_before, swap, swap - swap_before, free_mb());
        swap_before = swap;
    }
    in_before = in;
    out_before = out;
    draw_before = S.draw;
    tiles_before = raster_tile_loads;
    late_before = raster_tiles_late;
    if (raster_tiles_absent != absent_before) S.holes++;
    absent_before = raster_tiles_absent;
    faults_before = reads;
    raster_next_frame();
    if (++S.frames < REPORT) return;
    double n = S.frames;
    fprintf(stderr, "FRAMES %u: %.1f ms each, worst %.0f, over 36 ms: %u | game %.1f, waiting or helping %.1f | draw %.1f clear %.1f screen %.1f | "
            "draws %.0f (%.0f shared) polys %.0f tiles %.1f loaded of %.0f, late %u, 3D pictures %u | incomplete %u, steps left out %u | %ld MB free, %ld MB used, %ld MB swapped, code in memory %zu KB, dropped %zu KB (%ld reads), %zu KB fetched back\n", G.frames, total / n, S.frame_max, S.slow, S.game / n, S.wait / n, S.draw / n, S.clear / n, S.show / n,
            S.draws / n, S.shared / n, (G.polys - S.polys) / n, (raster_tile_loads - S.tiles) / n, (raster_tiles_used - S.tiles_used) / n, raster_tiles_late - S.tiles_late, S.scenes, S.holes, S.left, free_mb(),
            proc_value("/proc/self/status", "VmRSS:") / 1024, proc_value("/proc/self/status", "VmSwap:") / 1024,
            __atomic_load_n(&K.kb, __ATOMIC_RELAXED), __atomic_load_n(&K.lost, __ATOMIC_RELAXED), __atomic_load_n(&K.reads, __ATOMIC_RELAXED), __atomic_load_n(&K.back, __ATOMIC_RELAXED));
    report_costs(n);
    draw_before = 0;
    double last = S.last;
    memset(&S, 0, sizeof S);
    S.last = last;
    S.polys = G.polys;
    S.tiles = raster_tile_loads;
    S.tiles_used = raster_tiles_used;
    S.tiles_late = raster_tiles_late;
    total = 0;
}

static void lock(void) { pthread_mutex_lock(&G.lock); }
static void unlock(void) { pthread_mutex_unlock(&G.lock); }
static void warnf(const char *what) {
    if (G.warn) G.warn(what);
    else fprintf(stderr, "FNA3D: %s\n", what);
}
#define WARN_ONCE(msg) do { static int done_; if (!done_) { done_ = 1; warnf(msg); } } while (0)

/* ---- where the processor time goes ----
 * Every 5 ms of processor time of the game and render threads, note the running code. The counts go to profile.txt in
 * the save folder at the end: thread, file, offset, count. Samples in the C library, mostly copying, are also counted at
 * the place that called it, as thread "game-from" or "render-from". What runs after a frame that took too long is counted
 * once more as "game-slow" or "render-slow", which shows what is different in heavy rooms, and what runs while a room is
 * being made as "game-making". */
#ifdef __arm__
enum { SPOTS = 8192, GAME = 0, RENDER, SCREEN, THREADS, TABLES = 4 * THREADS };
static struct { uint32_t at[SPOTS], n[SPOTS], lost; } *spots;
static __thread int profiled;
static uint32_t libc_from, libc_to;
static void note_code(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    uint32_t pc = ((ucontext_t *)context)->uc_mcontext.arm_pc, caller = ((ucontext_t *)context)->uc_mcontext.arm_lr;
    if (!profiled) return;
    for (int from = 0; from < 4; from++) {
        if (from == 1 && !(pc >= libc_from && pc < libc_to)) continue;
        if (from == 2 && !after_slow) continue;
        if (from == 3 && !(making && profiled == GAME + 1)) continue;
        uint32_t at = (from == 1 ? caller : pc) >> 5, k = at * 2654435761u >> 19;
        typeof(*spots) *s = &spots[profiled - 1 + from * THREADS];
        int i = 0;
        for (; i < 64; i++, k = (k + 1) % SPOTS) if (s->at[k] == at || !s->at[k]) { s->at[k] = at; s->n[k]++; break; }
        if (i == 64) s->lost++;
    }
}
static void profile_thread(int which) {
    if (!spots) return;
    struct sigevent e;
    int32_t every[4] = {0, 5000000, 0, 5000000}; /* the kernel's own layout; C libraries differ */
    int timer;
    memset(&e, 0, sizeof e);
    e.sigev_notify = 4; /* SIGEV_THREAD_ID */
    e.sigev_signo = SIGPROF;
    ((int *)&e)[3] = (int)syscall(SYS_gettid);
    profiled = which + 1;
    if (!syscall(SYS_timer_create, CLOCK_THREAD_CPUTIME_ID, &e, &timer)) syscall(258 /* timer_settime */, timer, 0, every, NULL);
}
static void profile_start(void) {
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = note_code;
    a.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    char line[512];
    FILE *maps = fopen("/proc/self/maps", "r");
    while (maps && fgets(line, sizeof line, maps)) {
        unsigned long from, to;
        char mode[5];
        if (strstr(line, "/libc.so.6") && sscanf(line, "%lx-%lx %4s", &from, &to, mode) == 3 && mode[2] == 'x') { libc_from = from; libc_to = to; }
    }
    if (maps) fclose(maps);
    if (!spots && (spots = calloc(TABLES, sizeof *spots))) sigaction(SIGPROF, &a, NULL);
}
/* Mono knows the names of code it has compiled itself */
__attribute__((weak)) char *mono_pmip(void *);
static void profile_write(void) {
    char path[512], line[512];
    if (!spots || !getenv("HOME")) return;
    signal(SIGPROF, SIG_IGN);
    snprintf(path, sizeof path, "%s/profile.txt", getenv("HOME"));
    static const char *const names[TABLES] = {"game", "render", "screen", "game-from", "render-from", "screen-from", "game-slow", "render-slow", "screen-slow", "game-making", "-", "-"};
    uint32_t *compiled = calloc(TABLES * SPOTS, 4);
    FILE *out = fopen(path, "w"), *maps = fopen("/proc/self/maps", "r");
    while (out && maps && fgets(line, sizeof line, maps)) {
        unsigned long from, to, offset;
        char mode[5], file[256] = "-";
        if (sscanf(line, "%lx-%lx %4s %lx %*s %*s %255[^\n]", &from, &to, mode, &offset, file) < 4 || mode[2] != 'x') continue;
        const char *name = strrchr(file, '/');
        for (int w = 0; w < TABLES; w++)
            for (int k = 0; k < SPOTS; k++) {
                unsigned long at = (unsigned long)spots[w].at[k] << 5;
                if (spots[w].n[k] && at + 31 >= from && at < to) {
                    if (!strcmp(file, "-") && mono_pmip && compiled) compiled[w * SPOTS + k] = spots[w].n[k];
                    else fprintf(out, "%s %s %lx %u\n", names[w], name ? name + 1 : file, at - from + offset, spots[w].n[k]);
                    spots[w].n[k] = 0;
                }
            }
    }
    if (out) fflush(out);
    for (int w = 0; w < TABLES && out && maps && compiled && mono_pmip; w++)
        for (int k = 0; k < SPOTS; k++) {
            if (!compiled[w * SPOTS + k]) continue;
            uintptr_t at = (uintptr_t)spots[w].at[k] << 5;
            char *name = mono_pmip((void *)(at | 16)), *end;
            if (!name) { fprintf(out, "%s - %lx %u\n", names[w], (unsigned long)at, compiled[w * SPOTS + k]); continue; }
            while (*name == ' ') name++;
            if ((end = strstr(name, " + 0x"))) *end = 0;
            for (char *c = name; *c; c++) if (*c == ' ') *c = '_';
            fprintf(out, "%s compiled:%s 0 %u\n", names[w], name, compiled[w * SPOTS + k]);
        }
    free(compiled);
    if (out) { fprintf(out, "lost %u %u\n", spots[0].lost, spots[1].lost); fclose(out); }
    if (maps) fclose(maps);
}
#else
enum { GAME, RENDER, SCREEN };
static void profile_thread(int which) { (void)which; }
static void profile_start(void) {}
static void profile_write(void) {}
#endif

/* ---- job queue ---- */
static void settle(texture *t) {
    if (!t->pending) return;
    double t0 = now_ms();
    texture_settle(t);
    S.clear += now_ms() - t0;
}
static void run_job(job *j);
static void draw_polys(band *b);
static void finish_job(job *j) {
    run_job(j);
    if (!j->scene) free(j->heap); /* jobs of a 3D picture are kept and freed there */
}
static int scene_step(void);
static void *render_loop(void *arg) {
    (void)arg;
    profile_thread(RENDER);
    for (int quit = 0; !quit;) {
        pthread_mutex_lock(&Q.m);
        while (Q.head == Q.tail) { /* nothing else to do: go on with the 3D picture */
            pthread_mutex_unlock(&Q.m);
            int more = scene_step();
            pthread_mutex_lock(&Q.m);
            if (!more && Q.head == Q.tail) pthread_cond_wait(&Q.work, &Q.m);
        }
        pthread_mutex_unlock(&Q.m);
        job *j = &Q.jobs[Q.tail % JOBS]; /* only this thread changes tail */
        finish_job(j);
        quit = j->kind == QUIT;
        int frame_done = j->kind == SWAP;
        pthread_mutex_lock(&Q.m);
        Q.ring_tail = j->ring_end;
        Q.tail++;
        pthread_cond_broadcast(&Q.done);
        pthread_mutex_unlock(&Q.m);
        if (frame_done) /* a share of every frame, so that the 3D picture advances even without idle time */
            for (double end = now_ms() + SCENE_MS; scene_step() && now_ms() < end;) {}
    }
    return NULL;
}
/* Wait until that many jobs are finished. */
static void wait_for(unsigned count) {
    if (!Q.on) return;
    pthread_mutex_lock(&Q.m);
    if ((int)(Q.tail - count) < 0) {
        double t0 = now_ms();
        while ((int)(Q.tail - count) < 0) {
            if (Q.help_state == OFFERED) {
                band *b = Q.help;
                Q.help_state = TAKEN;
                pthread_mutex_unlock(&Q.m);
                b->cache = 1;
                double c0 = cpu_ms();
                draw_polys(b);
                c0 = cpu_ms() - c0;
                pthread_mutex_lock(&Q.m);
                Q.helped_cpu += c0;
                Q.help_state = HELPED;
                pthread_cond_signal(&Q.joined);
                continue;
            }
            Q.waiting++;
            pthread_cond_wait(&Q.done, &Q.m);
            Q.waiting--;
        }
        Q.waited += now_ms() - t0;
    }
    pthread_mutex_unlock(&Q.m);
}
static void wait_idle(void) { wait_for(Q.head); }
/* The functions below are called with the device lock held. submit returns the count to wait for. */
static unsigned submit(job *j) {
    if (!Q.on) { finish_job(j); return 0; }
    wait_for(Q.head + 1 - JOBS);
    j->ring_end = Q.ring_head;
    pthread_mutex_lock(&Q.m);
    Q.jobs[Q.head % JOBS] = *j;
    unsigned count = ++Q.head;
    pthread_cond_signal(&Q.work);
    pthread_mutex_unlock(&Q.m);
    return count;
}
/* Memory that lives until the job is done */
static uint8_t *job_memory(job *j, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (j->scene || n > RING / 4) return j->heap = malloc(n);
    size_t off = Q.ring_head % RING;
    if (off + n > RING) Q.ring_head += RING - off;
    pthread_mutex_lock(&Q.m);
    if (Q.ring_head + n - Q.ring_tail > RING && Q.head != Q.tail) {
        double t0 = now_ms();
        while (Q.ring_head + n - Q.ring_tail > RING && Q.head != Q.tail) pthread_cond_wait(&Q.done, &Q.m);
        Q.waited += now_ms() - t0;
    }
    pthread_mutex_unlock(&Q.m);
    uint8_t *p = Q.ring + Q.ring_head % RING;
    Q.ring_head += n;
    return p;
}
static void submit_ptr(int kind, void *ptr) {
    job j;
    memset(&j, 0, sizeof j);
    j.kind = kind;
    j.ptr = ptr;
    submit(&j);
}

/* ---- 3D pictures ----
 * The 3D scene behind the menus is one target that is cleared and then drawn, once per frame. The game thread marks
 * those jobs, and the render thread keeps them in a list instead of running them. It works through the list between
 * frames, drawing into a hidden copy, and copies the finished picture to the real target. While a picture is in progress
 * the game's newer versions of it are dropped. Whatever is about to change something the list uses finishes it first. */
static struct { /* for the game thread, with the device lock held */
    int on, open, skip, drawn;
    unsigned id, frame, seen; /* number of the current picture; frames sent; frame + 1 of the last picture asked for */
    texture *target;
    int busy;                 /* atomic: cleared by the render thread when the picture is shown */
} P3;
static struct { job *jobs; int n, cap, at, closed; texture hidden; } L; /* for the render thread */

static int scene_busy(void) { return __atomic_load_n(&P3.busy, __ATOMIC_ACQUIRE); }
static void submit_kind(int kind) {
    job j;
    memset(&j, 0, sizeof j);
    j.kind = kind;
    submit(&j);
}
static void scene_close(void) {
    if (P3.open) submit_kind(SCENE_END);
    P3.open = 0;
}
/* Complete the picture now. Later draws to its target go straight there. */
static void scene_finish(void) {
    if (!scene_busy()) return;
    scene_close();
    submit_kind(SCENE_RUN);
}
static void scene_release(unsigned user) { if (user && user == P3.id) scene_finish(); }
/* What to do with a clear or draw of the current target: 0 as usual, 1 add to the picture, -1 drop */
static int scene_takes(int clears_all) {
    texture *t = G.target;
    if (!P3.on || !t->solid) return 0;
    if (P3.target != t) {
        if (!clears_all || scene_busy()) return 0;
        P3.target = t;
        P3.open = P3.skip = 0;
        P3.seen = P3.frame - 1;
    }
    if (!clears_all) {
        P3.drawn = 1;
        if (P3.skip) return -1;
        if (!P3.open) scene_finish(); /* added after the picture was used */
        return P3.open;
    }
    if (P3.seen == P3.frame + 1) { /* a second clear in the same frame */
        if (!P3.drawn) return P3.skip ? -1 : P3.open;
        P3.on = 0; /* drawn more than once per frame: not the simple case this is for */
        P3.skip = 0;
        scene_finish();
        return 0;
    }
    int first = P3.seen != P3.frame; /* not asked for in the frame before: the old picture would be out of place */
    P3.seen = P3.frame + 1;
    P3.drawn = 0;
    scene_close();
    if (first) scene_finish();
    else if (scene_busy()) { P3.skip = 1; return -1; }
    P3.skip = 0;
    if (first) return 0;
    if (!++P3.id) P3.id = 1;
    P3.open = 1;
    __atomic_store_n(&P3.busy, 1, __ATOMIC_RELEASE);
    return 1;
}

/* ---- device and presentation ---- */
API void FNA3D_HookLogFunctions(log_fn i, log_fn w, log_fn e) { G.info = i; G.warn = w; G.err = e; }
API uint32_t FNA3D_PrepareWindowAttributes(void) { return 0; }
API void FNA3D_GetDrawableSize(void *window, int32_t *w, int32_t *h) { (void)window; *w = OUT_W; *h = OUT_H; }

static int target_scale(int w, int h) {
    int s = 1;
    while (w > (OUT_W + 1) * s || h > (OUT_H + 1) * s) s++; /* the HUD target has a one-pixel border */
    return s;
}

static void wait_shown(void) {
    if (!G.presenting) return;
    pthread_mutex_lock(&G.show_lock);
    while (G.showing) pthread_cond_wait(&G.show_cond, &G.show_lock);
    pthread_mutex_unlock(&G.show_lock);
}

static void make_backbuffer(const present_params *p) {
    scene_finish();
    wait_idle();
    texture_free(G.back);
    G.pp = *p;
    G.back = texture_new(p->w, p->h, target_scale(p->w, p->h));
    wait_shown();
    texture_free(G.front);
    G.front = G.presenting ? texture_new(p->w, p->h, target_scale(p->w, p->h)) : NULL;
    G.zb = p->depth ? &G.back_depth : NULL;
    if (!G.back || (G.presenting && !G.front)) { fputs("FNA3D: out of memory for the back buffer\n", stderr); abort(); }
    G.target = G.back;
    G.vp = (viewport){0, 0, p->w, p->h, 0, 1};
    G.scissor = (rect){0, 0, p->w, p->h};
}

static void open_screen(void) {
    const char *off = getenv("FNA3D_FB");
    if (off && *off == '0') return;
    G.fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (G.fd < 0) return;
    if (ioctl(G.fd, FBIOGET_VSCREENINFO, &G.var) || ioctl(G.fd, FBIOGET_FSCREENINFO, &G.fix) || G.var.bits_per_pixel != 32) goto fail;
    G.fb_len = (size_t)G.fix.line_length * G.var.yres_virtual;
    G.fb = mmap(NULL, G.fb_len, PROT_READ | PROT_WRITE, MAP_SHARED, G.fd, 0);
    if (G.fb != MAP_FAILED) { memset(G.fb, 0, G.fb_len); return; }
fail:
    G.fb = NULL;
    close(G.fd);
    G.fd = -1;
}

static void *present_loop(void *arg);
API void *FNA3D_CreateDevice(present_params *p, uint8_t debug) {
    (void)debug;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&G.lock, &a);
    if (!raster_init(4 << 20)) return NULL;
    G.samples = -1;
    G.blend = (blend_state){0, 1, 0, 0, 1, 0, {15, 15, 15, 15}, {255, 255, 255, 255}, -1};
    const char *fps = getenv("FNA3D_FPS");
    G.no_fps = fps && *fps == '0';
    open_screen();
    if (G.fb) profile_start();
    pthread_mutex_init(&G.show_lock, NULL);
    pthread_cond_init(&G.show_cond, NULL);
    G.presenting = G.fb && !pthread_create(&G.presenter, NULL, present_loop, NULL);
    make_backbuffer(p);
    const char *flat = getenv("FNA3D_FLAT"), *thread = getenv("FNA3D_THREAD");
    G.no_flat = flat && *flat == '0';
    pthread_mutex_init(&Q.m, NULL);
    pthread_cond_init(&Q.work, NULL);
    pthread_cond_init(&Q.done, NULL);
    pthread_cond_init(&Q.joined, NULL);
    Q.ring = malloc(RING);
    if (G.fb) profile_thread(GAME);
    Q.on = Q.ring && !(thread && *thread == '0') && !pthread_create(&Q.thread, NULL, render_loop, NULL);
    const char *split = getenv("FNA3D_SPLIT");
    P3.on = Q.on && !(split && *split == '0');
    if (Q.on) raster_start_reader();
    Q.resumed = now_ms();
    Q.cpu = cpu_ms();
    static pthread_t warm;
    if (G.fb && !warm) {
        if (pthread_create(&warm, NULL, keep_warm, NULL)) warm = 0;
        else pthread_detach(warm);
    }
    return &G;
}

API void FNA3D_DestroyDevice(void *d) {
    (void)d;
    if (Q.on) {
        lock();
        scene_finish();
        submit_ptr(QUIT, NULL);
        pthread_join(Q.thread, NULL);
        Q.on = 0;
        unlock();
    }
    raster_stop_reader();
    fprintf(stderr, "FNA3D: %u frames, %u polygons, %u tile loads, %u empty layers, %u shared draws, %u draws without depth test, %u skipped draws\n",
            G.frames, G.polys, raster_tile_loads, G.skipped, G.shared, G.depth_draws, G.bad_draws + G.bad_calls);
    wait_shown();
    if (G.fb) profile_write();
    warm_quit = 1;
    if (G.fb) { memset(G.fb, 0, G.fb_len); munmap(G.fb, G.fb_len); close(G.fd); G.fb = NULL; }
    texture_free(G.back);
    texture_drop_spares();
    free(L.hidden.px);
    free(L.jobs);
    memset(&L, 0, sizeof L);
    memset(&P3, 0, sizeof P3);
    G.back = G.target = NULL;
}

/* Frames shown per second, in the black bar above the picture. bar is the height of that bar. */
static void show_fps(uint8_t *base, int bar) {
    enum { X = 8, Y = 8, SIZE = 3, CHARS = 7 };
    static const uint16_t font[13] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717, 074744, 075744, 074717}; /* 0-9 F P S, 3x5 dots */
    static double since;
    static int shown, value;
    double now = now_ms();
    shown++;
    if (!since) { since = now; shown = 0; }
    if (now - since >= 500) {
        value = (int)(shown * 1000 / (now - since) + 0.5);
        since = now;
        shown = 0;
    }
    if (bar < Y + 5 * SIZE) return;
    int v = value > 999 ? 999 : value;
    int text[CHARS] = {v >= 100 ? v / 100 : -1, v >= 10 ? v / 10 % 10 : -1, v % 10, -1, 10, 11, 12};
    for (int y = 0; y < 5 * SIZE; y++) {
        uint32_t *row = (uint32_t *)(base + (size_t)(G.var.yres - 1 - Y - y) * G.fix.line_length) + G.var.xres - 1 - X; /* upside down, like the picture */
        for (int x = 0; x < CHARS * 4 * SIZE; x++) {
            int c = text[x / (4 * SIZE)], column = x / SIZE % 4;
            int on = c >= 0 && column < 3 && font[c] >> ((4 - y / SIZE) * 3 + 2 - column) & 1;
            row[-x] = on ? 0xffffffffu : 0xff000000u;
        }
    }
}

/* The panel is mounted upside down, so the image is turned by 180 degrees. */
static void show(const texture *t) {
    int zoom = t->sw * 2 <= (int)G.var.xres && t->sh * 2 <= (int)G.var.yres ? 2 : 1, w = t->sw * zoom, h = t->sh * zoom;
    int ox = ((int)G.var.xres - w) / 2, oy = ((int)G.var.yres - h) / 2, pages = G.var.yres_virtual / G.var.yres;
    if (ox < 0 || oy < 0) return;
    G.page = (G.page + 1) % (pages > 0 ? pages : 1);
    uint8_t *base = G.fb + (size_t)G.page * G.var.yres * G.fix.line_length;
    uint32_t line[OUT_W * 2];
    if (w > OUT_W * 2) return;
    for (int y = 0; y < h; y++) {
        if (y % zoom == 0) {
            const uint32_t *src = t->px + (size_t)(t->sh - 1 - y / zoom) * t->sw;
            int x = 0;
#ifdef __ARM_NEON
            for (; x + 8 * zoom <= w; x += 8 * zoom) {
                uint8x8x4_t p = vld4_u8((const uint8_t *)(src + t->sw - 8 - x / zoom)), o;
                uint8x8_t blue = p.val[2];
                p.val[2] = p.val[0];
                p.val[0] = blue;
                for (int k = 0; k < 3; k++) p.val[k] = vrev64_u8(p.val[k]);
                p.val[3] = vdup_n_u8(255);
                if (zoom == 1) { vst4_u8((uint8_t *)(line + x), p); continue; }
                for (int half = 0; half < 2; half++) {
                    for (int k = 0; k < 4; k++) o.val[k] = vzip_u8(p.val[k], p.val[k]).val[half];
                    vst4_u8((uint8_t *)(line + x + half * 8), o);
                }
            }
#endif
            for (; x < w; x++) {
                uint32_t c = src[t->sw - 1 - x / zoom];
                line[x] = 0xff000000u | (c & 0xff00) | (c >> 16 & 255) | (c & 255) << 16;
            }
        }
        memcpy(base + (size_t)(oy + y) * G.fix.line_length + ox * 4, line, (size_t)w * 4);
    }
    if (!G.no_fps) show_fps(base, oy);
    G.var.yoffset = G.page * G.var.yres;
    ioctl(G.fd, FBIOPAN_DISPLAY, &G.var); /* the driver itself waits for the display here */
}

/* Copying to the screen and waiting for it happen on the second CPU core. */
static void *present_loop(void *arg) {
    (void)arg;
    profile_thread(SCREEN);
    for (;;) {
        pthread_mutex_lock(&G.show_lock);
        while (!G.showing) pthread_cond_wait(&G.show_cond, &G.show_lock);
        pthread_mutex_unlock(&G.show_lock);
        show(G.front);
        pthread_mutex_lock(&G.show_lock);
        G.showing = 0;
        pthread_cond_broadcast(&G.show_cond);
        pthread_mutex_unlock(&G.show_lock);
    }
    return NULL;
}

static void run_swap(const job *j) {
    double t0 = now_ms();
    G.frames++;
    frames_done = G.frames;
    settle(G.back);
    const char *dump = getenv("FNA3D_DUMP");
    FILE *f = dump ? fopen(dump, "wb") : NULL;
    if (f) {
        fprintf(f, "P6 %d %d 255\n", G.back->sw, G.back->sh);
        for (int i = 0; i < G.back->sw * G.back->sh; i++) fwrite(&G.back->px[i], 1, 3, f);
        fclose(f);
    }
    if (G.presenting) {
        wait_shown();
        uint32_t *px = G.back->px;
        G.back->px = G.front->px;
        G.front->px = px;
        G.back->blank = 0;
        pthread_mutex_lock(&G.show_lock);
        G.showing = 1;
        pthread_cond_broadcast(&G.show_cond);
        pthread_mutex_unlock(&G.show_lock);
    } else if (G.fb) show(G.back);
    report_frame(t0, j);
}

API void FNA3D_SwapBuffers(void *d, rect *src, rect *dst, void *window) {
    (void)d; (void)src; (void)dst; (void)window;
    lock();
    scene_close();
    P3.frame++;
    job j;
    memset(&j, 0, sizeof j);
    j.kind = SWAP;
    j.wait_ms = Q.waited;
    j.where = Q.where;
    j.left = Q.left;
    Q.where = Q.left = 0;
    j.game_ms = now_ms() - Q.resumed - Q.waited;
    Q.waited = 0;
    double cpu = cpu_ms();
    j.cpu_ms = cpu - Q.cpu - Q.helped_cpu;
    Q.cpu = cpu;
    Q.helped_cpu = 0;
    unsigned before = Q.last_swap;
    Q.last_swap = submit(&j);
    unlock();
    wait_for(before); /* stay at most one frame ahead */
    Q.resumed = now_ms() - Q.waited; /* that wait counts towards the next frame */
}

API void FNA3D_ResetBackbuffer(void *d, present_params *p) { (void)d; lock(); make_backbuffer(p); unlock(); }
API void FNA3D_GetBackbufferSize(void *d, int32_t *w, int32_t *h) { (void)d; *w = G.pp.w; *h = G.pp.h; }
API int32_t FNA3D_GetBackbufferSurfaceFormat(void *d) { (void)d; return G.pp.format; }
API int32_t FNA3D_GetBackbufferDepthFormat(void *d) { (void)d; return G.pp.depth; }
API int32_t FNA3D_GetBackbufferMultiSampleCount(void *d) { (void)d; return 0; }

/* ---- state ---- */
API void FNA3D_SetViewport(void *d, viewport *v) { (void)d; G.vp = *v; }
API void FNA3D_SetScissorRect(void *d, rect *r) { (void)d; G.scissor = *r; }
API void FNA3D_GetBlendFactor(void *d, uint8_t *c) { (void)d; memcpy(c, G.blend.factor, 4); }
API void FNA3D_SetBlendFactor(void *d, uint8_t *c) { (void)d; memcpy(G.blend.factor, c, 4); }
API int32_t FNA3D_GetMultiSampleMask(void *d) { (void)d; return G.samples; }
API void FNA3D_SetMultiSampleMask(void *d, int32_t m) { (void)d; G.samples = m; }
API int32_t FNA3D_GetReferenceStencil(void *d) { (void)d; return G.stencil; }
API void FNA3D_SetReferenceStencil(void *d, int32_t s) { (void)d; G.stencil = s; }
API void FNA3D_SetBlendState(void *d, blend_state *b) { (void)d; G.blend = *b; }
API void FNA3D_SetDepthStencilState(void *d, uint8_t *s) { (void)d; G.ztest = s[0]; G.zwrite = s[1]; memcpy(&G.zfunc, s + 4, 4); }
API void FNA3D_ApplyRasterizerState(void *d, raster_state *r) { (void)d; G.rs = *r; }
API void FNA3D_VerifySampler(void *d, int32_t i, texture *t, sampler_state *s) {
    (void)d;
    if (i >= 0 && i < SLOTS) { G.tex[i] = t; G.samp[i] = *s; }
}
API void FNA3D_VerifyVertexSampler(void *d, int32_t i, texture *t, sampler_state *s) { (void)d; (void)i; (void)t; (void)s; }
API void FNA3D_ApplyVertexBufferBindings(void *d, vertex_binding *b, int32_t n, uint8_t updated, int32_t base) {
    (void)d; (void)updated; (void)base;
    if (n > VSLOTS) { WARN_ONCE("too many vertex buffers"); n = VSLOTS; }
    memcpy(G.vb, b, n * sizeof *b);
    G.nvb = n;
}
API void FNA3D_SetRenderTargets(void *d, target_binding *t, int32_t n, void *depth, int32_t fmt, uint8_t keep) {
    (void)d; (void)fmt; (void)keep;
    if (n > 1) WARN_ONCE("only the first render target is drawn");
    G.target = t && n > 0 && t->tex && (t->tex->drawn || t->tex->px) ? t->tex : G.back;
    G.zb = G.target != G.back ? depth : G.pp.depth ? &G.back_depth : NULL;
}
API void FNA3D_ResolveTarget(void *d, target_binding *t) { (void)d; (void)t; }

static void depth_fit(depth_buffer *b, int n) {
    if (b->n == n) return;
    b->n = n;
    b->uniform = 1;
    b->lo = b->hi = 1;
}
static int depth_alloc(depth_buffer *b) {
    if (b->cap >= b->n) return 1;
    free(b->z);
    b->z = malloc((size_t)b->n * sizeof(float));
    b->cap = b->z ? b->n : 0;
    return b->z != NULL;
}
/* The values themselves, valid for the given range, or NULL without memory */
static float *depth_values(depth_buffer *b, int from, int to) {
    if (!depth_alloc(b)) return NULL;
    if (b->uniform) for (int i = from; i < to; i++) b->z[i] = b->lo;
    b->uniform = 0;
    return b->z;
}
/* Result of testing one depth value everywhere: 1 passes, 0 fails, -1 depends on the pixel */
static int depth_everywhere(const depth_buffer *b, int func, float z) {
    float lo = b->lo, hi = b->hi;
    switch (func) {
    case 0: return 1;
    case 1: return 0;
    case 2: return z < lo ? 1 : z >= hi ? 0 : -1;
    case 3: return z <= lo ? 1 : z > hi ? 0 : -1;
    case 4: return z < lo || z > hi ? 0 : lo == hi ? 1 : -1;
    case 5: return z >= hi ? 1 : z < lo ? 0 : -1;
    case 6: return z > hi ? 1 : z <= lo ? 0 : -1;
    default: return z < lo || z > hi ? 1 : lo == hi ? 0 : -1;
    }
}

static void run_clear(const job *j) {
    texture *t = j->target;
    int n = t->sw * t->sh;
    if (j->options & 2 && j->zb) {
        depth_fit(j->zb, n);
        j->zb->uniform = 1;
        j->zb->lo = j->zb->hi = j->depth;
    }
    if (j->options & 1) {
        if (t->cleared != G.frames + 1) { t->cleared_before = t->cleared; t->cleared = G.frames + 1; }
        t->bounded = !j->color;
        memset(t->part, 0, sizeof t->part);
    }
    if (j->options & 1 && !(t->blank && !j->color)) { /* the pixels are written when something needs them */
        t->pending = 1;
        t->fill = j->color;
        t->blank = !j->color;
    }
}

API void FNA3D_Clear(void *d, int32_t options, float *c, float depth, int32_t stencil) {
    (void)d; (void)stencil;
    job j;
    memset(&j, 0, sizeof j);
    j.kind = CLEAR;
    j.options = options;
    j.depth = depth;
    for (int i = 0; i < 4; i++) {
        float q = c[i] * 255 + 0.5f;
        j.color |= (uint32_t)(q < 0 ? 0 : q > 255 ? 255 : q) << i * 8;
    }
    lock();
    int take = scene_takes(options & 1);
    if (take >= 0) {
        j.scene = take;
        j.target = G.target;
        j.zb = G.zb;
        G.target->seq = submit(&j);
    }
    unlock();
}

/* ---- textures ---- */
API texture *FNA3D_CreateTexture2D(void *d, int32_t fmt, int32_t w, int32_t h, int32_t levels, uint8_t rt) {
    (void)d; (void)levels;
    if (fmt) WARN_ONCE("texture format treated as Color");
    /* Plain textures get pixels on first use: a converted file may replace them. */
    if (rt) {
        G.last_rt = texture_new(w, h, target_scale(w, h));
        if (G.last_rt) G.last_rt->drawn = 1;
        return G.last_rt;
    }
    texture *t = calloc(1, sizeof *t);
    if (t) { t->w = t->sw = w; t->h = t->sh = h; t->scale = 1; }
    return t;
}
API void FNA3D_AddDisposeTexture(void *d, texture *t) {
    (void)d;
    lock();
    for (int i = 0; i < SLOTS; i++) if (G.tex[i] == t) G.tex[i] = NULL;
    if (G.target == t) G.target = G.back;
    if (G.last_rt == t) G.last_rt = NULL;
    if (P3.target == t) {
        scene_finish();
        P3.target = NULL;
    }
    if (t) scene_release(t->scene);
    submit_ptr(FREE_TEXTURE, t);
    unlock();
}
/* Not part of FNA3D, for MiyooHelper.dll: the game draws its scenery as thousands of 8x8 sprites. With this, a texture
 * without pixels becomes a piece of scenery, given as places in another texture, and is drawn as one sprite. */
API int32_t Miyoo_SetGrid(texture *t, texture *from, const cell *cells, int32_t n) {
    if (!t || !from || t->drawn || t->px || t->map || t->grid || !from->map || from->scale != 1 || t->sw % 8 || t->sh % 8 || n != t->sw / 8 * (t->sh / 8)) return 0;
    job j;
    memset(&j, 0, sizeof j);
    j.kind = SET_GRID;
    j.ptr = t;
    j.tex = from;
    j.heap = malloc((size_t)n * sizeof *cells);
    if (!j.heap) return 0;
    memcpy(j.heap, cells, (size_t)n * sizeof *cells);
    lock();
    t->grid = 1;
    from->seq = t->seq = submit(&j);
    unlock();
    return 1;
}
/* From MiyooHelper.dll, before each picture. what: 0 where the game is (1: the player steers the character; the others are in
 * report_frame), + 8 if it has made a room for this frame; 1 how many of its steps were left out after a stop; 2 whether it is
 * making a room at this moment. */
API void Miyoo_Note(int32_t what, int32_t value) {
    if (what == 0) { Q.where = value; Q.steered = (value & 7) == 1; }
    else if (what == 1) Q.left += value;
    else making = value;
}
API void FNA3D_SetTextureData2D(void *d, texture *t, int32_t x, int32_t y, int32_t w, int32_t h, int32_t level, void *data, int32_t len) {
    (void)d;
    if (!t || level) return;
    lock();
    if (t == P3.target) scene_finish();
    if (t->drawn) { /* it may share its pixels with other targets */
        wait_idle();
        settle(t);
        texture_own(t, 1);
    }
    if (t->scene && t->scene == P3.id && scene_busy()) { scene_finish(); wait_idle(); }
    wait_for(t == P3.target ? Q.head : t->seq);
    t->blank = t->bounded = 0;
    for (image *i = G.images; i; i = i->next)
        if (data == (void *)i) {
            texture *m = texture_map(i->path);
            if (m && m->w == t->w && m->h == t->h) { free(t->px); *t = *m; free(m); } /* a new texture, so nothing of it is cached */
            else { warnf("cannot map converted texture"); warnf(i->path); texture_free(m); }
            unlock();
            return;
        }
    if (!t->px && !t->map) t->px = calloc((size_t)t->sw * t->sh, 4);
    if (!t->px || x < 0 || y < 0 || w < 0 || h < 0 || x + w > t->w || y + h > t->h || (int64_t)len < (int64_t)w * h * 4)
        warnf("bad texture upload ignored");
    else
        for (int j = (y + t->scale - 1) / t->scale; j * t->scale < y + h; j++)
            for (int i = (x + t->scale - 1) / t->scale; i * t->scale < x + w; i++)
                memcpy(&t->px[(size_t)j * t->sw + i], (uint8_t *)data + ((size_t)(j * t->scale - y) * w + i * t->scale - x) * 4, 4);
    unlock();
}
API void FNA3D_GetTextureData2D(void *d, texture *t, int32_t x, int32_t y, int32_t w, int32_t h, int32_t level, void *data, int32_t len) {
    (void)d;
    if (!t || level || x < 0 || y < 0 || x + w > t->w || y + h > t->h || (int64_t)len < (int64_t)w * h * 4) return;
    lock();
    scene_finish();
    wait_idle(); /* reading converted art uses the renderer's tile cache */
    settle(t);
    raster_patience(0, 0);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            uint32_t c = t->px || t->map || t->cells ? texture_get(t, (x + i) / t->scale, (y + j) / t->scale) : 0;
            memcpy((uint8_t *)data + ((size_t)j * w + i) * 4, &c, 4);
        }
    unlock();
}
API void FNA3D_ReadBackbuffer(void *d, int32_t x, int32_t y, int32_t w, int32_t h, void *data, int32_t len) {
    FNA3D_GetTextureData2D(d, G.back, x, y, w, h, 0, data, len);
}
API void *FNA3D_CreateTexture3D(void *d, int32_t f, int32_t w, int32_t h, int32_t z, int32_t l) { (void)z; WARN_ONCE("3D textures unsupported"); return FNA3D_CreateTexture2D(d, f, w, h, l, 0); }
API void *FNA3D_CreateTextureCube(void *d, int32_t f, int32_t s, int32_t l, uint8_t rt) { WARN_ONCE("cube textures unsupported"); return FNA3D_CreateTexture2D(d, f, s, s, l, rt); }
API void FNA3D_SetTextureData3D(void) {}
API void FNA3D_SetTextureDataCube(void) {}
API void FNA3D_SetTextureDataYUV(void) {}
API void FNA3D_GetTextureData3D(void) {}
API void FNA3D_GetTextureDataCube(void) {}

/* Converted art: the file the game opens holds "MTXREF1 " and the path of the .mtx file. */
API void *FNA3D_Image_Load(int32_t (*rd)(void *, char *, int32_t), void (*skip)(void *, int32_t), int32_t (*eof)(void *),
                           void *ctx, int32_t *w, int32_t *h, int32_t *len, int32_t fw, int32_t fh, uint8_t zoom) {
    (void)skip; (void)eof; (void)fw; (void)fh; (void)zoom;
    image *im = calloc(1, sizeof *im);
    char head[8];
    int n = 0, k;
    *w = *h = *len = 0;
    if (!im || rd(ctx, head, 8) != 8 || memcmp(head, "MTXREF1 ", 8)) goto fail;
    while (n < (int)sizeof im->path - 1 && (k = rd(ctx, im->path + n, sizeof im->path - 1 - n)) > 0) n += k;
    im->path[strcspn(im->path, "\r\n")] = 0;
    texture *t = texture_map(im->path);
    if (!t) { warnf("converted texture missing or damaged"); warnf(im->path); goto fail; }
    im->w = *w = t->w;
    im->h = *h = t->h;
    *len = t->w * t->h * 4;
    texture_free(t);
    lock();
    im->next = G.images;
    G.images = im;
    unlock();
    return im;
fail:
    if (im && !n) WARN_ONCE("an image was not converted by build.sh");
    free(im);
    return NULL;
}
API void FNA3D_Image_Free(void *m) {
    lock();
    for (image **p = &G.images; *p; p = &(*p)->next)
        if (*p == m) { *p = (*p)->next; free(m); break; }
    unlock();
}
API void FNA3D_Image_SavePNG(void) { WARN_ONCE("saving images is unsupported"); }
API void FNA3D_Image_SaveJPG(void) { WARN_ONCE("saving images is unsupported"); }

/* ---- buffers ---- */
static void *new_buffer(int32_t size, int dyn) {
    buffer *b = calloc(1, sizeof *b);
    if (b && !(b->data = calloc(1, size > 0 ? size : 1))) { free(b); return NULL; }
    if (b) { b->size = size; b->dyn = dyn; }
    return b;
}
static void free_buffer(buffer *b) {
    lock();
    for (int i = 0; i < G.nvb; i++) if (G.vb[i].vb == b) G.vb[i].vb = NULL;
    if (b) {
        scene_release(b->scene);
        submit_ptr(FREE_BUFFER, b);
    }
    unlock();
}
API void *FNA3D_GenVertexBuffer(void *d, uint8_t dyn, int32_t usage, int32_t size) { (void)d; (void)usage; return new_buffer(size, dyn); }
API void *FNA3D_GenIndexBuffer(void *d, uint8_t dyn, int32_t usage, int32_t size) { (void)d; (void)usage; return new_buffer(size, dyn); }
API void FNA3D_AddDisposeVertexBuffer(void *d, buffer *b) { (void)d; free_buffer(b); }
API void FNA3D_AddDisposeIndexBuffer(void *d, buffer *b) { (void)d; free_buffer(b); }
static void before_write(buffer *b) {
    if (!b || b->dyn) return;
    lock();
    if (b->scene && b->scene == P3.id && scene_busy()) { scene_finish(); wait_idle(); }
    unlock();
    wait_for(b->seq);
    if (++b->writes > 3) b->dyn = 1;
}
static int in_range(const buffer *b, int64_t off, int64_t len) { return b && off >= 0 && len >= 0 && off + len <= b->size; }
/* Draws copy what they need from dynamic buffers but use fixed ones in place. The game rewrites one fixed buffer, the
 * mountain's billboards, in every frame: such a buffer becomes dynamic, or each write would have to wait for the scene. */
API void FNA3D_SetVertexBufferData(void *d, buffer *b, int32_t off, void *data, int32_t n, int32_t size, int32_t stride, int32_t opt) {
    (void)d; (void)opt;
    before_write(b);
    if (n <= 0 || !in_range(b, off, (int64_t)(n - 1) * stride + size)) return;
    if (size == stride) memcpy(b->data + off, data, (size_t)n * size); /* SpriteBatch sends its vertices as single bytes */
    else
        for (int i = 0; i < n; i++) memcpy(b->data + off + (size_t)i * stride, (uint8_t *)data + (size_t)i * size, size);
}
API void FNA3D_GetVertexBufferData(void *d, buffer *b, int32_t off, void *data, int32_t n, int32_t size, int32_t stride) {
    (void)d;
    if (n > 0 && in_range(b, off, (int64_t)(n - 1) * stride + size))
        for (int i = 0; i < n; i++) memcpy((uint8_t *)data + (size_t)i * size, b->data + off + (size_t)i * stride, size);
}
API void FNA3D_SetIndexBufferData(void *d, buffer *b, int32_t off, void *data, int32_t len, int32_t opt) {
    (void)d; (void)opt;
    before_write(b);
    if (in_range(b, off, len)) memcpy(b->data + off, data, len);
}
API void FNA3D_GetIndexBufferData(void *d, buffer *b, int32_t off, void *data, int32_t len) {
    (void)d;
    if (in_range(b, off, len)) memcpy(data, b->data + off, len);
}

/* ---- effects: parameters, techniques and passes of a compiled fx_2_0 file ---- */
typedef struct { const uint8_t *p; uint32_t len, pos; int bad; } reader;
static uint32_t word_at(reader *r, uint32_t off) {
    uint32_t v = 0;
    if (off > r->len || r->len - off < 4) r->bad = 1;
    else memcpy(&v, r->p + off, 4);
    return v;
}
static uint32_t word(reader *r) { uint32_t v = word_at(r, r->pos); r->pos += 4; return v; }
static char *name_at(reader *r, uint32_t off) {
    uint32_t n = word_at(r, off);
    if (r->bad || !off || !n) return NULL;
    if (n > r->len - off - 4) { r->bad = 1; return NULL; }
    char *s = calloc(1, n + 1);
    if (s) memcpy(s, r->p + off + 4, n);
    return s;
}

static void free_effect(effect *e) {
    for (int i = 0; i < e->d.params; i++) { free(e->d.param[i].v.name); free(e->d.param[i].v.semantic); free(e->d.param[i].v.values); }
    for (int i = 0; i < e->d.techniques; i++) {
        for (uint32_t k = 0; k < e->d.technique[i].passes; k++) free(e->d.technique[i].pass[k].name);
        free(e->d.technique[i].pass);
        free(e->d.technique[i].name);
    }
    free(e->d.param);
    free(e->d.technique);
    free(e->code);
    free(e);
}

static effect *parse_effect(const uint8_t *code, uint32_t len) {
    effect *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->code = malloc(len ? len : 1);
    memcpy(e->code, code, len);
    e->len = len;
    reader r = {e->code, len, 0, 0};
    if (word_at(&r, 0) == 0xbcf00bcfu) { /* XNA 4 wrapper: skip to the effect itself */
        uint32_t off = word_at(&r, 4);
        if (off > len) goto fail;
        r.p += off;
        r.len -= off;
    }
    if (word(&r) != 0xfeff0901u) goto fail;
    uint32_t start = word(&r);
    r.p += 8; r.len -= 8; r.pos = start; /* offsets count from here */
    uint32_t np = word(&r), nt = word(&r);
    r.pos += 4;
    uint32_t objects = word(&r);
    if (r.bad || np > 256 || nt > 64 || !nt) goto fail;
    e->d.objects = objects > 1024 ? 1024 : objects;
    e->d.param = calloc(np + 1, sizeof *e->d.param);
    e->d.technique = calloc(nt, sizeof *e->d.technique);
    for (uint32_t i = 0; i < np && !r.bad; i++) {
        uint32_t t = word(&r), val = word(&r);
        r.pos += 4;
        uint32_t na = word(&r);
        if (na > 256) goto fail;
        r.pos += na * 8;
        int32_t type = word_at(&r, t), cls = word_at(&r, t + 4);
        if ((type >= 10 && type <= 16) || cls == 5) continue; /* samplers, shaders and structs stay internal */
        fx_param *p = &e->d.param[e->d.params++];
        p->v.name = name_at(&r, word_at(&r, t + 8));
        p->v.semantic = name_at(&r, word_at(&r, t + 12));
        p->v.type = (sym_type){.cls = cls, .type = type, .elements = word_at(&r, t + 16)};
        uint32_t n = p->v.type.elements ? p->v.type.elements : 1;
        if (cls <= 3) {
            uint32_t cols = word_at(&r, t + 20), rows = word_at(&r, t + 24);
            if (cols > 4 || rows > 4 || n > 1024) goto fail;
            p->v.type.cols = cols;
            p->v.type.rows = rows;
            p->v.count = n * rows * 4;
            uint32_t *v = p->v.values = calloc(p->v.count + 4, 4);
            for (uint32_t row = 0; row < n * rows; row++) /* rows are padded to four values */
                for (uint32_t c = 0; c < cols; c++) v[row * 4 + c] = word_at(&r, val + (row * cols + c) * 4);
        } else {
            p->v.count = n;
            p->v.values = calloc(n, 4);
        }
    }
    for (uint32_t i = 0; i < nt && !r.bad; i++) {
        fx_technique *t = &e->d.technique[e->d.techniques++];
        t->name = name_at(&r, word(&r));
        uint32_t na = word(&r), n = word(&r);
        if (na > 256 || n > 64) goto fail;
        r.pos += na * 8;
        t->pass = calloc(n ? n : 1, sizeof *t->pass);
        for (uint32_t k = 0; k < n && !r.bad; k++) {
            t->pass[t->passes++].name = name_at(&r, word(&r));
            uint32_t pa = word(&r), ns = word(&r);
            if (pa > 256 || ns > 256) goto fail;
            r.pos += pa * 8 + ns * 16;
        }
    }
    if (r.bad) goto fail;
    e->current = e->d.technique;
    return e;
fail:
    free_effect(e);
    return NULL;
}

API void FNA3D_CreateEffect(void *d, uint8_t *code, uint32_t len, effect **out, fx_data **data) {
    (void)d;
    effect *e = parse_effect(code, len);
    if (!e) { fputs("FNA3D: cannot read an effect file\n", stderr); abort(); }
    *out = e;
    *data = &e->d;
}
API void FNA3D_CloneEffect(void *d, effect *src, effect **out, fx_data **data) {
    FNA3D_CreateEffect(d, src->code, src->len, out, data);
    for (int i = 0; i < src->d.params; i++) memcpy((*out)->d.param[i].v.values, src->d.param[i].v.values, src->d.param[i].v.count * 4);
    (*out)->current = (*out)->d.technique + (src->current - src->d.technique);
}
API void FNA3D_AddDisposeEffect(void *d, effect *e) { (void)d; lock(); if (G.fx == e) G.fx = NULL; if (G.vs == e) G.vs = NULL; free_effect(e); unlock(); }
API void FNA3D_SetEffectTechnique(void *d, effect *e, fx_technique *t) { (void)d; e->current = t; }
static const float *transform_of(const effect *e);
API void FNA3D_ApplyEffect(void *d, effect *e, uint32_t pass, uint32_t *changes) {
    (void)d;
    G.fx = e;
    e->pass = pass;
    if (transform_of(e)) G.vs = e;
    changes[0] = changes[2] = changes[4] = 0; /* no state changes come from the effect itself */
}
API void FNA3D_BeginPassRestore(void *d, effect *e, uint32_t *changes) { (void)d; (void)e; changes[0] = changes[2] = changes[4] = 0; }
API void FNA3D_EndPassRestore(void *d, effect *e) { (void)d; (void)e; }

static const float *matrix_param(const effect *e, const char *name) {
    for (int i = 0; e && i < e->d.params; i++) {
        const fx_value *v = &e->d.param[i].v;
        if (v->name && !strcmp(v->name, name) && v->type.type == 3 && v->count >= 16) return v->values;
    }
    return NULL;
}

static const float *transform_of(const effect *e) {
    static const char *const names[] = {"MatrixTransform", "WorldViewProj", "World"};
    const float *m = NULL;
    for (int i = 0; i < 3 && !m; i++) m = matrix_param(e, names[i]);
    return m;
}

/* ---- drawing ---- */
typedef struct { float p[4], uv[2]; uint32_t color; } shaded;
static int find_inputs(inputs *in, int base) {
    in->limit = 0x7fffffff;
    for (int b = 0; b < G.nvb; b++) {
        const vertex_binding *v = &G.vb[b];
        if (!v->vb || v->freq || v->stride <= 0) continue;
        for (int i = 0; i < v->count; i++) {
            const vertex_element *e = &v->elements[i];
            static const int bytes[12] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 8, 4, 8};
            if (e->index || e->format < 0 || e->format > 11) continue;
            int64_t start = (int64_t)(v->offset + base) * v->stride + e->offset;
            if (start < 0 || start + bytes[e->format] > v->vb->size) return 0;
            int count = (int)((v->vb->size - start - bytes[e->format]) / v->stride) + 1;
            const uint8_t *p = v->vb->data + start;
            if (e->usage == 0 && e->format <= 3 && !in->pos) { in->pos = p; in->pos_n = e->format + 1; in->stride[0] = v->stride; in->from[0] = b; }
            else if (e->usage == 2 && e->format <= 3 && !in->uv) { in->uv = p; in->uv_n = e->format + 1; in->stride[1] = v->stride; in->from[1] = b; }
            else if (e->usage == 1 && (e->format == 4 || e->format == 3) && !in->color) { in->color = p; in->color_float = e->format == 3; in->stride[2] = v->stride; in->from[2] = b; }
            else continue;
            if (count < in->limit) in->limit = count;
        }
    }
    return in->pos != NULL;
}

static int shade(const job *j, int i, shaded *o) {
    const inputs *in = &j->in;
    const float *matrix = j->has_matrix ? j->matrix : NULL;
    if (i < in->first || i >= in->limit) return 0;
    i -= in->first;
    float p[4] = {0, 0, 0, 1}, uv[4] = {0};
    /* fixed sizes keep these from becoming function calls */
    const uint8_t *from = in->pos + (size_t)i * in->stride[0];
    for (int k = 0; k < in->pos_n; k++) memcpy(&p[k], from + k * 4, 4);
    if (in->uv) {
        from = in->uv + (size_t)i * in->stride[1];
        memcpy(&uv[0], from, 4);
        if (in->uv_n > 1) memcpy(&uv[1], from + 4, 4);
    }
    o->uv[0] = uv[0];
    o->uv[1] = uv[1];
    o->color = 0xffffffffu;
    if (in->color && !in->color_float) memcpy(&o->color, in->color + (size_t)i * in->stride[2], 4);
    else if (in->color) {
        float c[4];
        memcpy(c, in->color + (size_t)i * in->stride[2], 16);
        o->color = 0;
        for (int k = 0; k < 4; k++) o->color |= (uint32_t)(c[k] <= 0 ? 0 : c[k] >= 1 ? 255 : c[k] * 255 + 0.5f) << k * 8;
    }
    for (int r = 0; r < 4; r++)
        o->p[r] = matrix ? matrix[r * 4] * p[0] + matrix[r * 4 + 1] * p[1] + matrix[r * 4 + 2] * p[2] + matrix[r * 4 + 3] * p[3] : p[r];
    return 1;
}

static vertex to_screen(const job *j, const shaded *s) {
    float k = 1.0f / j->target->scale, iw = 1 / s->p[3];
    return (vertex){((s->p[0] * iw * 0.5f + 0.5f) * j->vp.w + j->vp.x) * k, ((0.5f - s->p[1] * iw * 0.5f) * j->vp.h + j->vp.y) * k,
                    s->uv[0], s->uv[1], s->color, s->p[2] * iw, iw};
}

static int near_f(float a, float b, float e) { return fabsf(a - b) <= e; }

static int culled(const job *j, const vertex *v) {
    float a = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y); /* above 0: clockwise on screen */
    return (j->cull == 1 && a > 0) || (j->cull == 2 && a < 0);
}

/* Clip against the near plane, then draw what remains as one or two triangles. */
static void draw_space(band *part, const draw_state *s, const shaded *a, const shaded *b, const shaded *c) {
    const job *j = part->j;
    const shaded *in3[3] = {a, b, c};
    shaded out[4];
    vertex v[4];
    int n = 0;
    for (int side = 0; side < 4; side++) { /* wholly outside one edge of the view */
        int axis = side >> 1, all = 1;
        for (int i = 0; i < 3 && all; i++) all = side & 1 ? in3[i]->p[axis] > in3[i]->p[3] : in3[i]->p[axis] < -in3[i]->p[3];
        if (all) return;
    }
    int whole = 1;
    for (int i = 0; i < 3; i++) whole &= in3[i]->p[2] >= 0 && in3[i]->p[3] > 1e-3f;
    if (whole) { /* nothing to cut off near the eye */
        for (int i = 0; i < 3; i++) v[i] = to_screen(j, in3[i]);
        if (culled(j, v)) return;
        part->polys++;
        float top = s->cy0, end = s->cy1;
        if ((v[0].y < top && v[1].y < top && v[2].y < top) || (v[0].y > end && v[1].y > end && v[2].y > end)) return;
        n = 3;
    } else for (int i = 0; i < 3; i++) {
        const shaded *p = in3[i], *q = in3[(i + 1) % 3];
        float dp = least(p->p[2], p->p[3] - 1e-4f), dq = least(q->p[2], q->p[3] - 1e-4f);
        if (dp >= 0) out[n++] = *p;
        if ((dp >= 0) != (dq >= 0)) {
            float t = dp / (dp - dq);
            shaded *o = &out[n++];
            for (int k = 0; k < 4; k++) o->p[k] = p->p[k] + (q->p[k] - p->p[k]) * t;
            for (int k = 0; k < 2; k++) o->uv[k] = p->uv[k] + (q->uv[k] - p->uv[k]) * t;
            o->color = 0;
            for (int k = 0; k < 32; k += 8) {
                float x = p->color >> k & 255, y = q->color >> k & 255;
                o->color |= (uint32_t)(x + (y - x) * t + 0.5f) << k;
            }
            if (o->p[3] < 1e-4f) o->p[3] = 1e-4f;
        }
    }
    if (n < 3) return;
    if (!whole) {
        for (int i = 0; i < n; i++) v[i] = to_screen(j, &out[i]);
        if (culled(j, v)) return;
        part->polys++;
    }
    if (s->depth && s->zwrite)
        for (int i = 0; i < n; i++) { /* the margin covers rounding between the corners */
            part->zb->lo = least(part->zb->lo, v[i].z - 1e-5f);
            part->zb->hi = most(part->zb->hi, v[i].z + 1e-5f);
        }
    raster_tri3(s, v);
    if (n == 4) {
        vertex w[3] = {v[0], v[2], v[3]};
        raster_tri3(s, w);
    }
}

static inline int index_at(const uint8_t *p, int wide, int first, int n) {
    if (!p) return first + n;
    return wide ? (int)((const uint32_t *)p)[first + n] : ((const uint16_t *)p)[first + n];
}

/* Drawing state and clip rectangle of a job */
static draw_state state_of(const job *j) {
    draw_state s = {.target = j->target, .tex = j->tex, .wrap_u = j->wrap_u, .wrap_v = j->wrap_v, .src = j->blend.src, .dst = j->blend.dst,
                    .func = j->blend.func, .asrc = j->blend.asrc, .adst = j->blend.adst, .afunc = j->blend.afunc, .zfunc = j->zfunc, .zwrite = j->zwrite};
    memcpy(&s.factor, j->blend.factor, 4);
    for (int c = 0; c < 4; c++) if (j->blend.mask[0] >> c & 1) s.mask |= 255u << c * 8;
    int k = j->target->scale;
    s.cx0 = j->vp.x / k; s.cy0 = j->vp.y / k;
    s.cx1 = (j->vp.x + j->vp.w + k - 1) / k; s.cy1 = (j->vp.y + j->vp.h + k - 1) / k;
    if (j->scissor_on) {
        const rect *r = &j->scissor;
        int x0 = r->x / k, y0 = r->y / k, x1 = (r->x + r->w + k - 1) / k, y1 = (r->y + r->h + k - 1) / k;
        if (x0 > s.cx0) s.cx0 = x0;
        if (y0 > s.cy0) s.cy0 = y0;
        if (x1 < s.cx1) s.cx1 = x1;
        if (y1 < s.cy1) s.cy1 = y1;
    }
    raster_prepare(&s);
    return s;
}

/* Without perspective a vertex takes a third of the work of shade and to_screen, with the same result. */
static int is_simple(const job *j) {
    const float *m = j->matrix;
    return j->type == 0 && j->has_matrix && m[12] == 0 && m[13] == 0 && m[14] == 0 && m[15] == 1 && j->in.pos_n == 3 && j->in.uv && j->in.uv_n == 2 && j->in.color && !j->in.color_float;
}
static int simple(const job *j, float k, int i, vertex *v) {
    const inputs *in = &j->in;
    const float *m = j->matrix;
    if (i < in->first || i >= in->limit) return 0;
    i -= in->first;
    float p[3], uv[2];
    memcpy(p, in->pos + (size_t)i * in->stride[0], 12);
    memcpy(uv, in->uv + (size_t)i * in->stride[1], 8);
    memcpy(&v->color, in->color + (size_t)i * in->stride[2], 4);
    float x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3], y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
    v->x = ((x * 0.5f + 0.5f) * j->vp.w + j->vp.x) * k;
    v->y = ((0.5f - y * 0.5f) * j->vp.h + j->vp.y) * k;
    v->u = uv[0];
    v->v = uv[1];
    v->z = 0;
    v->iw = 1;
    return 1;
}

/* Is q the fourth corner of a parallelogram that begins with these three? Then put it in its place. */
static int closes(vertex v[4], vertex q) {
    if (!near_f(q.x, v[1].x + v[2].x - v[0].x, 0.01f) || !near_f(q.y, v[1].y + v[2].y - v[0].y, 0.01f) ||
        !near_f(q.u, v[1].u + v[2].u - v[0].u, 1e-5f) || !near_f(q.v, v[1].v + v[2].v - v[0].v, 1e-5f)) return 0;
    v[3] = v[2];
    v[2] = q;
    return 1;
}
/* Two triangles forming a parallelogram with even colour, as SpriteBatch sends. i: their six vertices; a, b and c: the
 * first three, ready. Leaves its corners in v, whose first three are filled in already. */
static int is_quad(const job *j, const int i[6], const shaded *a, const shaded *b, const shaded *c, int depth, vertex v[4]) {
    shaded e;
    if (i[4] != i[2] || i[5] != i[1] || a->color != b->color || a->color != c->color || !shade(j, i[3], &e) || e.color != a->color ||
        fabsf(e.p[3] - a->p[3]) > 1e-5f || (depth && e.p[2] != a->p[2])) return 0;
    return closes(v, to_screen(j, &e));
}
/* Whether the draw is one rectangle over all of its target */
static int covers_target(const job *j, const draw_state *s, vertex v[4]) {
    if (j->type || j->prims != 2) return 0;
    int i[6];
    shaded a, b, c;
    for (int k = 0; k < 6; k++) i[k] = index_at(j->index, j->wide, j->first, k);
    if (!shade(j, i[0], &a) || !shade(j, i[1], &b) || !shade(j, i[2], &c) || a.p[3] <= 1e-6f) return 0;
    if (fabsf(a.p[3] - b.p[3]) > 1e-5f || fabsf(a.p[3] - c.p[3]) > 1e-5f) return 0;
    v[0] = to_screen(j, &a); v[1] = to_screen(j, &b); v[2] = to_screen(j, &c);
    return is_quad(j, i, &a, &b, &c, 0, v) && !culled(j, v) && raster_covers(s, v, 4, 0, s->target->sh) &&
           fabsf(v[0].x) < 1e5f && fabsf(v[1].x) < 1e5f && fabsf(v[0].y) < 1e5f && fabsf(v[2].y) < 1e5f && fabsf(v[0].u) < 1e5f && fabsf(v[1].u) < 1e5f && fabsf(v[0].v) < 1e5f && fabsf(v[2].v) < 1e5f;
}

/* A layer such as the HUD is mostly empty. Cut the clip rectangle down to where a sprite shows the used part of its texture;
 * returns 0 when nothing is left. */
static int narrow(draw_state *s, const vertex *v) {
    const texture *t = s->tex;
    const vertex *a = v, *b = v + 2;
    int across = near_f(v[1].x, b->x, 1e-3f) && near_f(v[1].y, a->y, 1e-3f) && near_f(v[1].u, b->u, 1e-6f) && near_f(v[1].v, a->v, 1e-6f);
    int down = near_f(v[1].x, a->x, 1e-3f) && near_f(v[1].y, b->y, 1e-3f) && near_f(v[1].u, a->u, 1e-6f) && near_f(v[1].v, b->v, 1e-6f);
    if (!(across || down) || a->x == b->x || a->y == b->y || a->u == b->u || a->v == b->v) return 1;
    if (!(a->u >= 0 && a->u <= 1 && b->u >= 0 && b->u <= 1 && a->v >= 0 && a->v <= 1 && b->v >= 0 && b->v <= 1)) return 1;
    if (t->part[0] >= t->part[2] || t->part[1] >= t->part[3]) return 0;
    float w = (float)t->w / t->scale, h = (float)t->h / t->scale;
    float x0 = a->x + ((t->part[0] - 2) / w - a->u) / (b->u - a->u) * (b->x - a->x), x1 = a->x + ((t->part[2] + 2) / w - a->u) / (b->u - a->u) * (b->x - a->x);
    float y0 = a->y + ((t->part[1] - 2) / h - a->v) / (b->v - a->v) * (b->y - a->y), y1 = a->y + ((t->part[3] + 2) / h - a->v) / (b->v - a->v) * (b->y - a->y);
    float left = least(x0, x1) - 1, right = most(x0, x1) + 2, top = least(y0, y1) - 1, low = most(y0, y1) + 2;
    if (!(fabsf(left) < 1e6f && fabsf(right) < 1e6f && fabsf(top) < 1e6f && fabsf(low) < 1e6f)) return 1;
    if (left > s->cx0) s->cx0 = (int)left;
    if (right < s->cx1) s->cx1 = (int)right;
    if (top > s->cy0) s->cy0 = (int)top;
    if (low < s->cy1) s->cy1 = (int)low;
    return s->cx0 < s->cx1 && s->cy0 < s->cy1;
}
static void enclose(band *part, const vertex *v, int n) {
    for (int i = 0; i < n; i++) {
        part->box[0] = least(part->box[0], v[i].x); part->box[1] = least(part->box[1], v[i].y);
        part->box[2] = most(part->box[2], v[i].x); part->box[3] = most(part->box[3], v[i].y);
    }
}

static void draw_polys(band *part) {
    const job *j = part->j;
    draw_state s = state_of(j);
    depth_buffer *zb = part->zb;
    int nothing = part->nothing, z0 = part->r0 * s.target->sw, z1 = part->r1 * s.target->sw;
    s.cache = part->cache;
    raster_patience(s.cache, part->patience);
    if (s.cy0 < part->r0) s.cy0 = part->r0;
    if (s.cy1 > part->r1) s.cy1 = part->r1;
    if (part->quad) {
        s.lazy = part->lazy;
        s.under = part->under;
        part->whole = 1;
        if (!part->thin || s.lazy || narrow(&s, part->quad)) raster_poly(&s, part->quad, 4);
        part->polys++;
        return;
    }

#define INDEX(n) index_at(j->index, j->wide, j->first, n)
    if (!zb && is_simple(j)) {
        float k = 1.0f / j->target->scale;
        for (int p = 0; p < j->prims;) {
            int o = p * 3, i1 = INDEX(o + 1), i2 = INDEX(o + 2), n = 3;
            vertex v[4], e;
            p++;
            if (!simple(j, k, INDEX(o), &v[0]) || !simple(j, k, i1, &v[1]) || !simple(j, k, i2, &v[2])) { part->bad++; continue; }
            if (p < j->prims && INDEX(o + 4) == i2 && INDEX(o + 5) == i1 && v[0].color == v[1].color && v[0].color == v[2].color &&
                simple(j, k, INDEX(o + 3), &e) && e.color == v[0].color && closes(v, e)) { p++; n = 4; }
            if (culled(j, v)) continue;
            part->polys++;
            if (nothing) continue;
            draw_state c = s;
            if (!part->thin || n != 4 || narrow(&c, v)) raster_poly(&c, v, n);
            enclose(part, v, n);
        }
        return;
    }
    for (int p = 0; p < j->prims;) {
        int o = j->type == 0 ? p * 3 : p, i0 = INDEX(o), i1 = INDEX(o + 1), i2 = INDEX(o + 2);
        shaded a, b, c;
        if (j->type == 1 && p & 1) { int t = i0; i0 = i1; i1 = t; }
        p++;
        if (!shade(j, i0, &a) || !shade(j, i1, &b) || !shade(j, i2, &c)) { part->bad++; continue; }
        int flat = fabsf(a.p[3] - b.p[3]) <= 1e-5f && fabsf(a.p[3] - c.p[3]) <= 1e-5f, fill = 0;
        float z = 0;
        if (zb) {
            int all = -1;
            if (flat && !G.no_flat && a.p[3] > 1e-4f && a.p[2] >= 0 && a.p[2] == b.p[2] && a.p[2] == c.p[2]) all = depth_everywhere(zb, s.zfunc, z = a.p[2] / a.p[3]);
            if (!all) continue;
            if (all < 0) {
                s.depth = depth_values(zb, z0, z1);
                part->whole = 1;
                draw_space(part, &s, &a, &b, &c);
                continue;
            }
            fill = s.zwrite && !(zb->uniform && zb->lo == z);
        } else if (!flat) {
            part->whole = 1;
            draw_space(part, &s, &a, &b, &c);
            continue;
        }
        if (a.p[3] <= 1e-6f) continue;
        vertex v[4] = {to_screen(j, &a), to_screen(j, &b), to_screen(j, &c)};
        int n = 3;
        if (j->type == 0 && p < j->prims) { /* draw the two halves of a sprite as one */
            int six[6] = {i0, i1, i2, INDEX(o + 3), INDEX(o + 4), INDEX(o + 5)};
            if (is_quad(j, six, &a, &b, &c, zb != NULL, v)) { p++; n = 4; }
        }
        if (culled(j, v)) continue;
        if (!nothing) {
            draw_state c = s; /* the depth below is written for all of the shape */
            if (!part->thin || n != 4 || narrow(&c, v)) raster_poly(&c, v, n);
            enclose(part, v, n);
        }
        if (fill && raster_covers(&s, v, n, part->r0, part->r1)) {
            zb->uniform = 1;
            zb->lo = zb->hi = z;
        } else if (fill && (s.depth = depth_values(zb, z0, z1))) {
            raster_fill_depth(&s, v, n, z);
            zb->lo = least(zb->lo, z);
            zb->hi = most(zb->hi, z);
        }
        part->polys++;
    }
#undef INDEX
}

/* Note where a layer is no longer empty */
static void grow(texture *t, const band *b) {
    if (!t->bounded || b->box[0] > b->box[2]) { t->bounded &= !b->whole; return; }
    if (b->whole || !(b->box[0] > -1e6f && b->box[1] > -1e6f && b->box[2] < 1e6f && b->box[3] < 1e6f)) { t->bounded = 0; return; }
    int x0 = (int)b->box[0] - 2, y0 = (int)b->box[1] - 2, x1 = (int)b->box[2] + 2, y1 = (int)b->box[3] + 2, *p = t->part;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->sw) x1 = t->sw;
    if (y1 > t->sh) y1 = t->sh;
    if (x0 >= x1 || y0 >= y1) return;
    if (p[0] >= p[2]) { p[0] = x0; p[1] = y0; p[2] = x1; p[3] = y1; return; }
    if (x0 < p[0]) p[0] = x0;
    if (y0 < p[1]) p[1] = y0;
    if (x1 > p[2]) p[2] = x1;
    if (y1 > p[3]) p[3] = y1;
}

/* Draw with whatever help is at hand. */
static void draw_shared(const job *j) {
    texture *t = j->target;
    depth_buffer *zb = j->ztest ? j->zb : NULL;
    band all = {.j = j, .r1 = t->sh, .zb = zb};
    if (j->ztest && !zb) G.depth_draws++;
    if (zb) depth_fit(zb, t->sw * t->sh);
    /* A cleared layer, such as an unused HUD, leaves the picture as it is under the usual blend modes. */
    int dst = j->blend.dst, adst = j->blend.adst;
    all.nothing = j->tex && j->tex->px && j->tex->blank && !j->blend.func && !j->blend.afunc && (dst == 0 || dst == 3 || dst == 5) && (adst == 0 || adst == 3 || adst == 5);
    all.thin = j->tex && j->tex->px && j->tex->bounded && !j->wrap_u && !j->wrap_v && !j->blend.func && !j->blend.afunc && (dst == 0 || dst == 3 || dst == 5) && (adst == 0 || adst == 3 || adst == 5);
    all.box[0] = all.box[1] = 1e9f;
    all.box[2] = all.box[3] = -1e9f;
    /* Art that is still on the card: a target cleared in this frame and the last is drawn again in the next one, so parts may be
     * missing for a moment. While the player steers, that is better than a stop. Otherwise only when the card hangs. */
    if (t->cleared == G.frames + 1 && t->cleared_before == G.frames && G.frames) all.patience = j->calm ? 1000 : 20;
    if (all.nothing) G.skipped++;
    if (all.nothing && (!zb || !j->zwrite)) return;
    int blank = t->blank;
    if (!all.nothing) t->blank = 0;
    if (j->tex) settle(j->tex); /* even for an empty layer: shapes sloped in depth still read it */

    if (j->tex && j->tex->map && !j->tex->mip[0] && j->has_matrix) { /* a 3D surface: prepare the distant copies */
        shaded v[3];
        int ok = 1;
        for (int i = 0; i < 3; i++) ok = ok && shade(j, index_at(j->index, j->wide, j->first, i), &v[i]);
        if (ok && (fabsf(v[0].p[3] - v[1].p[3]) > 1e-3f || fabsf(v[0].p[3] - v[2].p[3]) > 1e-3f)) texture_mips(j->tex);
    }

    draw_state s = state_of(j);
    vertex quad[4];
    if (all.nothing) {
        settle(t);
        texture_own(t, 1);
    } else {
        if (!zb && covers_target(j, &s, quad)) {
            if (t != G.back && t != &L.hidden && raster_copies(&s, quad, blank || (t->pending && !t->fill))) {
                texture_share(t, j->tex);
                t->bounded = j->tex->bounded;
                memcpy(t->part, j->tex->part, sizeof t->part);
                G.polys++;
                return;
            }
            all.quad = quad;
            all.lazy = t->pending;
            all.under = t->fill;
            texture_own(t, !t->pending);
            t->pending = 0;
        } else {
            settle(t);
            texture_own(t, 1);
        }
    }
    int y0 = s.cy0 > 0 ? s.cy0 : 0, y1 = s.cy1 < t->sh ? s.cy1 : t->sh, offered = 0;
    band top = all, low = all;
    if (Q.on && !all.nothing && y1 - y0 >= 32) {
        top.r1 = low.r0 = (y0 + y1) / 2;
        pthread_mutex_lock(&Q.m);
        if (Q.waiting && (!zb || depth_alloc(zb))) {
            if (zb) {
                top.own = low.own = *zb;
                top.zb = &top.own;
                low.zb = &low.own;
            }
            Q.help = &low;
            Q.help_state = OFFERED;
            offered = 1;
            pthread_cond_broadcast(&Q.done);
        }
        pthread_mutex_unlock(&Q.m);
    }
    if (!offered) {
        draw_polys(&all);
        if (!all.nothing) grow(t, &all);
        G.polys += all.polys;
        G.bad_draws += all.bad;
        return;
    }
    draw_polys(&top);
    pthread_mutex_lock(&Q.m);
    int mine = Q.help_state == OFFERED; /* nobody came: do it here */
    if (!mine) while (Q.help_state != HELPED) pthread_cond_wait(&Q.joined, &Q.m);
    Q.help_state = NO_HELP;
    pthread_mutex_unlock(&Q.m);
    if (mine) draw_polys(&low);
    else { S.shared++; G.shared++; }
    G.polys += top.polys;
    G.bad_draws += top.bad;
    grow(t, &top);
    grow(t, &low);
    if (!zb) return;
    if (top.own.uniform && low.own.uniform && top.own.lo == low.own.lo) *zb = top.own;
    else { /* at least one half holds real values now */
        depth_values(&top.own, 0, top.r1 * t->sw);
        depth_values(&low.own, low.r0 * t->sw, zb->n);
        zb->uniform = 0;
        zb->lo = least(top.own.lo, low.own.lo);
        zb->hi = most(top.own.hi, low.own.hi);
    }
}

static void run_draw(const job *j) {
    double t0 = now_ms(), clear = S.clear;
    draw_shared(j);
    double ms = now_ms() - t0 - (S.clear - clear);
    S.draw += ms;
    S.draws++;
    int key[7] = {j->target->sw, j->target->sh, j->tex ? j->tex->sw : 0, j->tex ? j->tex->sh : 0, j->blend.src, j->blend.dst, j->ztest};
    for (int i = 0; i < COSTS; i++) {
        cost *c = &costs[i];
        if (c->n && (memcmp(c->key, key, sizeof key) || strcmp(c->fx, j->fx))) continue;
        if (!c->n) { memcpy(c->key, key, sizeof key); strcpy(c->fx, j->fx); }
        c->n++;
        c->ms += ms;
        break;
    }
}

/* Runs a little of the current 3D picture. Returns 0 when there is nothing to do. */
static int scene_step(void) {
    enum { PART = 256 }; /* polygons at a time; even, so that sprites stay whole */
    if (L.at < L.n) {
        job *j = &L.jobs[L.at], part = *j;
        texture *real = j->target;
        if (!L.at && !L.hidden.px) {
            L.hidden = (texture){.w = real->w, .h = real->h, .scale = real->scale, .sw = real->sw, .sh = real->sh, .blank = real->blank};
            L.hidden.px = malloc((size_t)real->sw * real->sh * 4);
            if (!L.hidden.px) { fputs("FNA3D: out of memory for the 3D picture\n", stderr); abort(); }
            settle(real);
            memcpy(L.hidden.px, real->px, (size_t)real->sw * real->sh * 4);
        }
        part.target = &L.hidden;
        int last = 1;
        if (j->kind == CLEAR) run_clear(&part);
        else {
            if (j->type == 0 && j->prims > PART) {
                part.prims = PART;
                j->prims -= PART;
                j->first += PART * 3;
                last = 0;
            }
            run_draw(&part);
        }
        if (last) { free(j->heap); L.at++; }
        return 1;
    }
    if (!L.closed) return 0;
    if (L.n) {
        texture *real = L.jobs[0].target;
        settle(&L.hidden);
        real->pending = 0;
        texture_own(real, 0);
        memcpy(real->px, L.hidden.px, (size_t)real->sw * real->sh * 4);
        real->blank = L.hidden.blank;
        real->bounded = 0;
        S.scenes++;
    }
    free(L.hidden.px);
    memset(&L.hidden, 0, sizeof L.hidden);
    L.n = L.at = L.closed = 0;
    __atomic_store_n(&P3.busy, 0, __ATOMIC_RELEASE);
    return 1;
}
static void scene_add(const job *j) {
    if (L.n == L.cap) {
        L.cap = L.cap ? L.cap * 2 : 64;
        L.jobs = realloc(L.jobs, (size_t)L.cap * sizeof *L.jobs);
        if (!L.jobs) { fputs("FNA3D: out of memory for the 3D picture\n", stderr); abort(); }
    }
    L.jobs[L.n++] = *j;
}

static void run_job(job *j) {
    if (j->scene) { scene_add(j); return; }
    switch (j->kind) {
    case SCENE_END: L.closed = 1; break;
    case SCENE_RUN: while (scene_step()) {} break;
    case DRAW: run_draw(j); break;
    case CLEAR: run_clear(j); break;
    case SWAP: run_swap(j); break;
    case FREE_TEXTURE: texture_free(j->ptr); break;
    case SET_GRID: if (texture_set_grid(j->ptr, j->tex, j->heap)) j->heap = NULL; break;
    case FREE_DEPTH: free(((depth_buffer *)j->ptr)->z); free(j->ptr); break;
    case FREE_BUFFER: free(((buffer *)j->ptr)->data); free(j->ptr); break;
    }
}

/* Copy the vertices and indices a draw uses out of dynamic buffers, which the game refills for every batch. */
static int copy_inputs(job *j, buffer *ib, int count) {
    int lo = 0x7fffffff, hi = -1, size = j->wide ? 4 : 2, copy_vb = 0;
    inputs *in = &j->in;
    size_t need = 0, at[VSLOTS] = {0}, len[VSLOTS] = {0};
    for (int b = 0; b < G.nvb; b++)
        if (G.vb[b].vb && ((in->from[0] == b) || (in->uv && in->from[1] == b) || (in->color && in->from[2] == b)))
            if (G.vb[b].vb->dyn) copy_vb |= 1 << b;
    if (!copy_vb && !(ib && ib->dyn)) return 1;
    if (copy_vb) {
        if (j->index)
            for (int n = 0; n < count; n++) {
                int i = index_at(j->index, j->wide, j->first, n);
                if (i < lo) lo = i;
                if (i > hi) hi = i;
            }
        else { lo = j->first; hi = j->first + count - 1; }
        if (lo < 0) lo = 0;
        if (hi >= in->limit) hi = in->limit - 1;
        if (hi < lo) return 0;
        in->limit = hi + 1;
        in->first = lo;
        const uint8_t **attr[3] = {&in->pos, &in->uv, &in->color};
        for (int a = 0; a < 3; a++) if (*attr[a]) *attr[a] += (size_t)lo * in->stride[a];
    }
    const uint8_t *start[VSLOTS] = {0};
    const uint8_t **attr[3] = {&in->pos, &in->uv, &in->color};
    for (int a = 0; a < 3; a++) {
        int b = in->from[a];
        if (*attr[a] && copy_vb >> b & 1 && (!start[b] || *attr[a] < start[b])) start[b] = *attr[a];
    }
    for (int b = 0; b < G.nvb; b++) if (copy_vb >> b & 1) {
        const buffer *v = G.vb[b].vb;
        size_t left = v->data + v->size - start[b], want = (size_t)(hi - lo + 1) * G.vb[b].stride;
        at[b] = need;
        len[b] = want < left ? want : left;
        need += (len[b] + 15) & ~(size_t)15;
    }
    size_t index_at_ = need, index_len = ib && ib->dyn ? (size_t)count * size : 0;
    uint8_t *mem = job_memory(j, need + index_len);
    if (!mem) return 0;
    for (int b = 0; b < G.nvb; b++) if (copy_vb >> b & 1) memcpy(mem + at[b], start[b], len[b]);
    for (int a = 0; a < 3; a++) {
        int b = in->from[a];
        if (*attr[a] && copy_vb >> b & 1) *attr[a] = mem + at[b] + (*attr[a] - start[b]);
    }
    if (index_len) {
        memcpy(mem + index_at_, j->index + (size_t)j->first * size, index_len);
        j->index = mem + index_at_;
        j->first = 0;
    }
    return 1;
}

static void draw_call(int type, int base, int first, int prims, buffer *ib, int wide) {
    job j;
    memset(&j, 0, sizeof j);
    j.kind = DRAW;
    int take = scene_takes(0);
    if (take < 0) return;
    j.scene = take;
    if (type > 1 || prims <= 0 || !find_inputs(&j.in, base)) { G.bad_calls++; WARN_ONCE("skipped a draw with unsupported geometry"); return; }
    int count = type == 0 ? prims * 3 : prims + 2;
    if (ib && !in_range(ib, (int64_t)first * (wide ? 4 : 2), (int64_t)count * (wide ? 4 : 2))) { G.bad_calls++; return; }
    j.type = type; j.first = first; j.prims = prims; j.wide = wide;
    j.index = ib ? ib->data : NULL;
    j.calm = !Q.steered;
    j.target = G.target; j.zb = G.zb; j.vp = G.vp; j.scissor = G.scissor; j.blend = G.blend;
    j.scissor_on = G.rs.scissor; j.cull = G.rs.cull;
    j.ztest = G.ztest; j.zwrite = G.zwrite; j.zfunc = G.zfunc;
    if (j.in.uv && G.tex[0] && (G.tex[0]->drawn || G.tex[0]->px || G.tex[0]->map || G.tex[0]->grid)) {
        j.tex = G.tex[0];
        j.wrap_u = G.samp[0].u == 0;
        j.wrap_v = G.samp[0].v == 0;
    }
    const char *fx = G.fx && G.fx->current && G.fx->current->name ? G.fx->current->name : "-";
    snprintf(j.fx, sizeof j.fx, "%.15s", fx);
    if (!strcmp(fx, "Easing") && G.tex[1] && (G.tex[1]->drawn || G.tex[1]->px || G.tex[1]->map)) {
        /* blending between two textures: show whichever is closer */
        for (int i = 0; i < G.fx->d.params; i++) {
            const fx_value *e = &G.fx->d.param[i].v;
            if (e->name && !strcmp(e->name, "ease") && *(float *)e->values > 0.5f) j.tex = G.tex[1];
        }
    }
    if (j.tex == j.target) { G.bad_calls++; WARN_ONCE("skipped a draw reading its own target"); return; }
    if (j.tex && j.tex == P3.target) scene_close(); /* the picture is complete once it is used */
    const float *m = transform_of(G.vs);
    if (m) { memcpy(j.matrix, m, sizeof j.matrix); j.has_matrix = 1; }
    else WARN_ONCE("an effect has no known transform matrix");
    if (Q.on && !copy_inputs(&j, ib, count)) { G.bad_calls++; return; }
    unsigned seq = submit(&j);
    j.target->seq = seq;
    if (j.tex) j.tex->seq = seq;
    if (ib) ib->seq = seq;
    for (int b = 0; b < G.nvb; b++) if (G.vb[b].vb) G.vb[b].vb->seq = seq;
    if (!j.scene) return;
    if (j.tex) j.tex->scene = P3.id;
    if (ib) ib->scene = P3.id;
    for (int b = 0; b < G.nvb; b++) if (G.vb[b].vb) G.vb[b].vb->scene = P3.id;
    if (j.tex && j.tex->drawn) scene_finish(); /* that target may be drawn again before the picture is done */
}

static void draw(int type, int base, int first, int prims, buffer *ib, int wide) {
    lock();
    draw_call(type, base, first, prims, ib, wide);
    unlock();
}

API void FNA3D_DrawIndexedPrimitives(void *d, int32_t type, int32_t base, int32_t min, int32_t n, int32_t first, int32_t prims, buffer *ib, int32_t size) {
    (void)d; (void)min; (void)n;
    if (ib) draw(type, base, first, prims, ib, size == 1);
}
API void FNA3D_DrawInstancedPrimitives(void) { WARN_ONCE("instancing unsupported"); }
API void FNA3D_DrawPrimitives(void *d, int32_t type, int32_t first, int32_t prims) { (void)d; draw(type, 0, first, prims, NULL, 0); }

/* ---- render buffers, queries and capabilities ---- */
API void *FNA3D_GenColorRenderbuffer(void *d, int32_t w, int32_t h, int32_t f, int32_t n, void *t) { (void)d; (void)w; (void)h; (void)f; (void)n; (void)t; return calloc(1, sizeof(depth_buffer)); }
/* Large targets with depth hold 3D scenes: the mountain behind the menus. They are stored at half size to be fast enough. */
API void *FNA3D_GenDepthStencilRenderbuffer(void *d, int32_t w, int32_t h, int32_t f, int32_t n) {
    (void)d; (void)f; (void)n;
    lock();
    texture *t = G.last_rt; /* FNA creates the depth buffer right after its texture */
    if (t && t->w == w && t->h == h && t->sw > 320 && !t->seq) {
        texture *half = texture_new(w, h, t->scale * 2);
        if (half) { free(t->px); *t = *half; t->drawn = t->solid = 1; free(half); }
    }
    G.last_rt = NULL;
    unlock();
    return calloc(1, sizeof(depth_buffer));
}
API void FNA3D_AddDisposeRenderbuffer(void *d, depth_buffer *b) {
    (void)d;
    if (!b) return;
    lock();
    if (G.zb == b) G.zb = NULL;
    scene_finish();
    submit_ptr(FREE_DEPTH, b);
    unlock();
}
API void *FNA3D_CreateQuery(void *d) { (void)d; return calloc(1, 4); }
API void FNA3D_AddDisposeQuery(void *d, void *q) { (void)d; free(q); }
API void FNA3D_QueryBegin(void *d, void *q) { (void)d; (void)q; }
API void FNA3D_QueryEnd(void *d, void *q) { (void)d; (void)q; }
API uint8_t FNA3D_QueryComplete(void *d, void *q) { (void)d; (void)q; return 1; }
API int32_t FNA3D_QueryPixelCount(void *d, void *q) { (void)d; (void)q; return 0; }
API uint8_t FNA3D_SupportsDXT1(void *d) { (void)d; return 0; }
API uint8_t FNA3D_SupportsS3TC(void *d) { (void)d; return 0; }
API uint8_t FNA3D_SupportsHardwareInstancing(void *d) { (void)d; return 0; }
API uint8_t FNA3D_SupportsNoOverwrite(void *d) { (void)d; return 0; }
API void FNA3D_GetMaxTextureSlots(void *d, int32_t *t, int32_t *v) { (void)d; *t = SLOTS; *v = 4; }
API int32_t FNA3D_GetMaxMultiSampleCount(void *d, int32_t f, int32_t n) { (void)d; (void)f; (void)n; return 0; }
API void FNA3D_SetStringMarker(void *d, const char *s) { (void)d; (void)s; }
