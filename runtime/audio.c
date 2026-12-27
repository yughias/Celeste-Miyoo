/* Sound for the Miyoo Mini: plays the files made by tools/convert_audio.py behind the FMOD Studio calls the game makes.
 *
 * It is linked into libfmodstudio.so.10 over the silent functions of tools/make_silent_fmod.py, which stay in use for
 * every call that is not here. Without sound files, or with MIYOO_AUDIO=0, events exist but play nothing.
 *
 * Threads: the game's calls only change wanted state, under one lock. The sound thread takes that lock for its short
 * control step, then mixes 256 samples (8 ms at 32 kHz, 11 ms at 24 kHz) without it. A reader thread fetches sound data from the card in
 * 16 KB pages into a fixed pool, so a slow card never holds up the game or the mixer. A helper process (player.c)
 * owns the sound device and is fed through a small pipe.
 *
 * Times on an event's timeline are in 1/48000 s, as in the original files. Volumes are in dB, pitches in semitones. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define API __attribute__((visibility("default")))
enum { MOST_RATE = 32000, N = 256, BLOCK = 505, PAGE = 16384, PAGES = 208, VOICES = 40, MIXED = 28, INSTANCES = 192,
       PLAYS = 256, BUFFERS = 24, VALUES = 26 };
enum { OK = 0, INVALID_HANDLE = 30, INVALID_PARAM = 31, TRUNCATED = 65, NOT_FOUND = 74 };
enum { PLAYING, SUSTAINING, STOPPED, STARTING, STOPPING };
enum { E_LOWPASS = 1, E_HIGHPASS, E_EQ, E_PAN, E_COMPRESSOR, E_REVERB, E_ECHO, E_THREE, E_DISTORTION, E_SEND, E_SIDECHAIN };
#define SILENCE (-79.f)

/* ---- The event file: see TABLES in tools/convert_audio.py ---- */
typedef struct { int32_t at, n; } list;
typedef struct { int32_t block, samples, channels, original; } sound_t; /* original: channels before the conversion */
typedef struct { float x, y, shape; int32_t step; } point_t;
typedef struct { int32_t source, curve; } control_t;
typedef struct { int32_t type; float v[10]; } modulator_t;
typedef struct { int32_t index, method, mapping; list controls, mods; } property_t;
typedef struct { int32_t name, output; float volume, pitch; list pre, post, props; int32_t order, vca; } bus_t;
typedef struct { int32_t kind; list numbers, props; int32_t target; float level; list side; } effect_t;
typedef struct { int32_t kind, what; float volume, pitch; int32_t loops, flags; float chance, delay[2], seek, intensity; int32_t trim, out;
                 list props, entries; int32_t mode, most; float low, high; list stubs; } instrument_t;
typedef struct { int32_t row; float weight; } entry_t;
typedef struct { int32_t row; float value; int32_t from; } stub_t; /* a parameter of a nested event; from: the parameter here that it follows, or -1 */
typedef struct { int32_t row, start, len; } box_t;
typedef struct { int32_t row, par; float start, len; } zone_t;
typedef struct { int32_t start, end, to; list conditions; int32_t unit, times; float chance; int32_t priority, loop, length, in, out; } jump_t;
typedef struct { int32_t par; float low, high; } condition_t;
typedef struct { int32_t name; float low, high, def, up, down, spare; int32_t type; list props; } param_t;
typedef struct { int32_t at, top, bottom; float bpm; } tempo_t;
typedef struct { int32_t name, flags, snapshot, most, steal; list buses, effects, params, boxes, locked, zones, jumps, sustain, tempo; int32_t end; } event_t;
typedef struct { int32_t priority; float intensity; list props, changes; } snapshot_t;
typedef struct { int32_t what, row, index; float value; } change_t;
typedef struct { int32_t name; float volume; } vca_t;

static struct {
    const sound_t *sound; const float *number; const point_t *point; const list *curve, *mapping; const control_t *control;
    const modulator_t *modulator; const property_t *property; const bus_t *bus; const effect_t *effect; const instrument_t *instrument;
    const entry_t *entry; const stub_t *stub; const box_t *box; const zone_t *zone; const jump_t *jump; const condition_t *condition;
    const param_t *param; const tempo_t *tempo; const int32_t *sustain; const event_t *event; const snapshot_t *snapshot;
    const change_t *change; const vca_t *vca; const char *text;
} D;
static const int sizes[] = {sizeof(sound_t), 4, sizeof(point_t), 8, 8, sizeof(control_t), sizeof(modulator_t), sizeof(property_t), sizeof(bus_t),
    sizeof(effect_t), sizeof(instrument_t), sizeof(entry_t), sizeof(stub_t), sizeof(box_t), sizeof(zone_t), sizeof(jump_t), sizeof(condition_t),
    sizeof(param_t), sizeof(tempo_t), 4, sizeof(event_t), sizeof(snapshot_t), sizeof(change_t), sizeof(vca_t), 1};
enum { TABLES = sizeof sizes / sizeof *sizes, T_EVENT = 20, T_BUS = 8, T_EFFECT = 9, T_INSTRUMENT = 10, T_VCA = 23 };
static int count[TABLES];
static int sample_rate = MOST_RATE; /* of all sounds and of the mixer; the event file says it */
static double step_time;            /* one mixer step on a timeline */
static int events, globals, global_effects, vcas; /* shared buses and effects come first in their tables */

/* ---- State ---- */
typedef struct { float v[VALUES], level, env, side, *mem; int pos, active; float set[16]; int last; } fx_rt;
typedef struct { float db, pitch, l, r, now_l, now_r, *buf; int needs, tail, started; float volume; int mute, paused; } bus_rt;
typedef struct instance instance;
typedef struct play {
    const instrument_t *d;
    instance *in;
    struct play *up;
    int row, live, children, loops, box, locked, zone, voice, waiting, last, out, left; /* left: the timeline has passed the end of its box */
    instance *child;
    double t;                /* time since it began */
    double at;               /* for what is on the timeline itself: the cursor's place, or the last one inside its box */
    double rel;              /* time since its release began, or -1 */
    double delay, spawn;
    float db, pitch;
    uint32_t seed;
} play;
struct instance {
    int shared, used, generation, state, ready, released, hold, paused, depth, cues, region, silent;
    const event_t *e;
    int row;
    instance *parent;
    int parent_bus;
    play *owner;
    double pos, end, t, rel, tail;
    float volume, pitch, x, y, z, intensity, order, strength;
    float want[24], now[24];
    int begun, resume;
    int command, start, from_ms;     /* wanted by the game: 1 stop, 2 stop now; start; a new place on the timeline or -1 */
    uint8_t *fired;            /* for each zone: the value has been inside since it last sounded */
    uint32_t seed;
    bus_rt *bus;
    fx_rt *fx;
    uint8_t *turn;
};
typedef struct {
    const sound_t *s;
    play *p;
    int used, fresh, dying, loop, wait, ready_waits, fade; /* fade: steps left of a slow fade in or out */
    int64_t pos;              /* in samples, 32 binary places */
    float pitch, l, r, now_l, now_r, scale, scale_step;
    float *to;
    int target;               /* the bus `to` belongs to: a shared one, -1 the output, -2 one of the event's own; then `shared` stands in */
    int shared;
    int block[2];
    int16_t pcm[2][2][BLOCK]; /* two decoded blocks, two channels */
} voice;
static instance I[INSTANCES];
static play P[PLAYS];
static voice V[VOICES];
static bus_rt *G;
static fx_rt *GF;
static uint8_t *Gturn;
static float *vca_volume, listener[3] = {0, 0, -345};
static float mix[BUFFERS][N * 2], master[N * 2];
static int mix_used[BUFFERS], sounding[INSTANCES], sounding_n; /* events for the mixer, which must not look at the rest */
static uint32_t random_state = 2463534242u, started;
static pthread_mutex_t lock;
static _Atomic int running;
static int silent = 1, dirty = 1;
static uint8_t *last_entry; /* what each list of alternatives played last, for all copies of an event */
static struct { unsigned steps, late, waits, voices; float peak; double work; } stat_;

static float frand(void) {
    random_state ^= random_state << 13; random_state ^= random_state >> 17; random_state ^= random_state << 5;
    return (random_state >> 8) / 16777216.f;
}
static float noise(uint32_t seed, uint32_t k) { /* the same answer every time for the same owner: 0 to 1 */
    uint32_t h = seed ^ k * 2654435761u;
    h ^= h >> 16; h *= 0x45d9f3bu; h ^= h >> 16; h *= 0x45d9f3bu; h ^= h >> 16;
    return (h >> 8) / 16777216.f;
}
static float amp(float db) { return db <= SILENCE ? 0 : db == 0 ? 1 : powf(10, db * 0.05f); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---- Sound data: a pool of pages filled by the reader thread ---- */
enum { EMPTY, WANTED, LOADING, READY };
static struct { int page, state, urgency; unsigned used; } slot[PAGES];
static uint8_t *pool;
static uint16_t *slot_of; /* page -> slot + 1 */
static int sounds_fd = -1, page_count;
static unsigned clock_;
static pthread_mutex_t pages_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pages_wake = PTHREAD_COND_INITIALIZER;
static struct { unsigned reads; double longest, total; } card;

/* Fill the most urgent wanted page. Called with pages_lock held. */
static int read_page(void) {
    int best = -1;
    for (int i = 0; i < PAGES; i++)
        if (slot[i].state == WANTED && (best < 0 || slot[i].urgency < slot[best].urgency)) best = i;
    if (best < 0) return 0;
    slot[best].state = LOADING;
    off_t at = (off_t)slot[best].page * PAGE;
    pthread_mutex_unlock(&pages_lock);
    double t = now();
    ssize_t got = pread(sounds_fd, pool + best * PAGE, PAGE, at);
    if (got < 0) got = 0;
    if (got < PAGE) memset(pool + best * PAGE + got, 0, PAGE - got);
    posix_fadvise(sounds_fd, at, PAGE, POSIX_FADV_DONTNEED); /* our pool holds it; leave memory to the game */
    t = now() - t;
    pthread_mutex_lock(&pages_lock);
    slot[best].state = READY;
    card.reads++;
    card.total += t;
    if (t > card.longest) card.longest = t;
    return 1;
}

static void *reader(void *a) {
    (void)a;
    pthread_mutex_lock(&pages_lock);
    while (running)
        if (!read_page()) pthread_cond_wait(&pages_wake, &pages_lock);
    pthread_mutex_unlock(&pages_lock);
    return NULL;
}

/* Ask for a page; return its data if it is there. Lower urgency is served first. */
static const uint8_t *page(int p, int urgency) {
    const uint8_t *r = NULL;
    if (p < 0 || p >= page_count) return NULL;
    pthread_mutex_lock(&pages_lock);
    int i = slot_of[p] - 1;
    if (i < 0) {
        for (int k = 0; k < PAGES; k++) {
            if (slot[k].state == LOADING || (slot[k].state != EMPTY && slot[k].used + 2 > clock_)) continue; /* in use */
            if (slot[k].state == EMPTY) { i = k; break; }
            if (i < 0 || slot[k].used < slot[i].used) i = k;
        }
        if (i >= 0) {
            if (slot[i].state != EMPTY) slot_of[slot[i].page] = 0;
            slot[i].page = p; slot[i].state = WANTED; slot[i].urgency = urgency;
            slot_of[p] = i + 1;
            pthread_cond_signal(&pages_wake);
        }
    }
    if (i >= 0) {
        slot[i].used = clock_;
        if (slot[i].state == WANTED && urgency < slot[i].urgency) slot[i].urgency = urgency;
        if (slot[i].state == READY) r = pool + i * PAGE;
    }
    pthread_mutex_unlock(&pages_lock);
    return r;
}

static int64_t place(const sound_t *s, int64_t sample, int channel) { /* where a sample's block is in the file */
    return ((int64_t)s->block + sample / BLOCK * s->channels + channel) * 256;
}

/* Ask for `ahead` samples of a sound from a position on. True if the first of them are there. */
static int prepare(const sound_t *s, int64_t from, int ahead, int loop, int urgency) {
    int ready = 1;
    if (from < 0) from = 0;
    for (int64_t k = from; k < from + ahead; k += PAGE / 256 / s->channels * BLOCK) {
        int64_t at = k;
        if (at >= s->samples) { if (!loop) break; at %= s->samples; }
        const uint8_t *p = page(place(s, at, 0) / PAGE, urgency + (int)((k - from) / 1000));
        if (k == from) {
            ready = p != NULL;
            int64_t more = at + BLOCK < s->samples ? at + BLOCK : at;
            if (!page(place(s, more, s->channels - 1) / PAGE, urgency)) ready = 0;
        }
    }
    if (loop && from + ahead >= s->samples) page(place(s, 0, 0) / PAGE, urgency + 10);
    return ready;
}

static const int16_t steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
    173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
    1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635,
    13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t moves[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
static int16_t change_of[89][16]; /* what each code adds at each step size */
static uint8_t next_of[89][16];

static void make_tables(void) {
    for (int i = 0; i < 89; i++)
        for (int c = 0; c < 16; c++) {
            int s = steps[i], d = (s >> 3) + (c & 4 ? s : 0) + (c & 2 ? s >> 1 : 0) + (c & 1 ? s >> 2 : 0), n = i + moves[c & 7];
            d = c & 8 ? -d : d;
            change_of[i][c] = d < -32768 ? -32768 : d > 32767 ? 32767 : d;
            next_of[i][c] = n < 0 ? 0 : n > 88 ? 88 : n;
        }
}

static void decode(const uint8_t *b, int16_t *out) {
    int v = (int16_t)(b[0] | b[1] << 8), i = b[2] > 88 ? 88 : b[2];
    *out++ = v;
    for (int k = 4; k < 256; k++)
        for (int c = b[k], half = 0; half < 2; half++, c >>= 4) {
            v += change_of[i][c & 15];
            i = next_of[i][c & 15];
            v = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
            *out++ = v;
        }
}

/* The decoded block that holds a sample, for each channel */
static int fetch(voice *v, int b, const int16_t *out[2]) {
    int k = b & 1, ok = 1;
    if (v->block[k] != b) {
        for (int c = 0; c < v->s->channels; c++) {
            int64_t at = place(v->s, (int64_t)b * BLOCK, c);
            const uint8_t *p = page(at / PAGE, 0);
            if (p) decode(p + at % PAGE, v->pcm[k][c]);
            else { memset(v->pcm[k][c], 0, sizeof v->pcm[k][c]); ok = 0; }
        }
        v->block[k] = ok ? b : -1;
        if (!ok) stat_.late++;
    }
    out[0] = v->pcm[k][0];
    out[1] = v->pcm[k][v->s->channels - 1];
    return ok;
}

/* ---- Automation ---- */
static float curve(list l, float x) {
    const point_t *p = D.point + l.at;
    int n = l.n;
    if (!n) return 0;
    if (x <= p[0].x) return p[0].y;
    if (x >= p[n - 1].x) return p[n - 1].y;
    int i = 0;
    while (i + 2 < n && x >= p[i + 1].x) i++;
    if (p[i].step || p[i + 1].x <= p[i].x) return p[i].y;
    float t = (x - p[i].x) / (p[i + 1].x - p[i].x), s = p[i].shape;
    if (s > 0.001f) t = powf(t, 1 + s * 3);              /* bends down, then rises late */
    else if (s < -0.001f) t = 1 - powf(1 - t, 1 - s * 3); /* rises early */
    return p[i].y + (p[i + 1].y - p[i].y) * t;
}

static float between(float a, float b, float t, int db) { /* volumes fade like a mixer's fader, not evenly in dB */
    if (!db) return a + (b - a) * t;
    float x = powf(10, a / 40), y = powf(10, b / 40), v = x + (y - x) * t;
    return v < 0.0101f ? -80 : 40 * log10f(v);
}

static float envelope(const float *v, double t, double rel, int db) { /* initial, peak, sustain, attack, hold, decay, release */
    if (rel >= 0) {
        float from = envelope(v, t - rel, -1, db);
        return rel >= v[6] ? v[0] : between(from, v[0], rel / v[6], db);
    }
    if (t < v[3]) return between(v[0], v[1], t / v[3], db);
    t -= v[3];
    if (v[1] == v[2] || t < v[4]) return v[1];
    t -= v[4];
    return t < v[5] ? between(v[1], v[2], t / v[5], db) : v[2];
}

typedef struct { instance *in; play *p; double t, rel; uint32_t seed; } owner;

static float automate(const owner *o, list props, int index, float base) {
    for (int i = 0; i < props.n; i++) {
        const property_t *p = D.property + props.at + i;
        if (p->index != index) continue;
        float sum = 0, most = -1e9f, least = 1e9f, product = 1;
        for (int k = 0; k < p->controls.n; k++) {
            const control_t *c = D.control + p->controls.at + k;
            float x = c->source >= 0 ? (o->in ? o->in->now[c->source] : 0) : c->source == -1 ? (o->in ? (float)o->in->pos : 0)
                    : o->p ? (float)(o->p->box < 0 || (o->p->up && !o->p->locked) ? o->p->t * 48000 : o->p->up ? o->in->pos : o->p->at) : 0;
            float v = curve(D.curve[c->curve], x);
            v = curve(D.mapping[p->mapping], v);
            if (index == 3 && p->method == 4) v *= 0.01f; /* a snapshot's strength is in percent: a share of it, not a multiple */
            sum += v; product *= v;
            if (v > most) most = v;
            if (v < least) least = v;
        }
        if (p->controls.n) base = p->method == 0 ? least : p->method == 1 ? most : p->method == 2 ? base + sum : p->method == 3 ? sum / p->controls.n : base * product;
        for (int k = 0; k < p->mods.n; k++) {
            const modulator_t *m = D.modulator + p->mods.at + k;
            if (m->type == 0) {
                float v = envelope(m->v, o->t, o->rel, m->v[0] <= -79);
                base = p->method == 4 ? base * v * 0.01f : p->method == 2 ? base + v : v;
            } else {
                float r = noise(o->seed, props.at + i * 31 + k);
                if (index == 11) base = r * m->v[0];
                else if (index == 1) base += (r * 2 - 1) * m->v[0] * 0.24f; /* percent of 24 semitones */
                else base += (r - 0.5f) * m->v[0];
            }
        }
    }
    return base;
}

static float release_time(list props) {
    float most = 0;
    for (int i = 0; i < props.n; i++)
        for (int k = 0; k < D.property[props.at + i].mods.n; k++) {
            const modulator_t *m = D.modulator + D.property[props.at + i].mods.at + k;
            if (m->type == 0 && m->v[6] > most) most = m->v[6];
        }
    return most;
}

/* ---- Voices ---- */
static double voice_time(const instance *in, const play *p) { return (in->pos - D.box[p->box].start) * (sample_rate / 48000.0); }

static voice *new_voice(void) {
    voice *best = NULL;
    for (int i = 0; i < VOICES; i++) {
        if (!V[i].used) { best = &V[i]; break; }
        if (V[i].dying && !best) best = &V[i];
    }
    if (!best) return NULL;
    memset(best, 0, offsetof(voice, pcm));
    best->used = best->fresh = 1;
    best->block[0] = best->block[1] = -1;
    best->pitch = best->scale = 1;
    return best;
}

/* Leave a copy of a voice behind that fades out, and free the original for a new position */
static void ghost(voice *v, int slow) {
    voice *g = v->fresh ? NULL : new_voice();
    if (!g || g == v) return;
    memcpy(g, v, sizeof *g);
    g->dying = 1;
    g->p = NULL;
    g->fade = slow;
}

static void seek_voice(voice *v, double sample, int slow) {
    ghost(v, slow);
    v->pos = (int64_t)(sample * 4294967296.0);
    v->wait = 0;
    if (v->pos < 0) { v->wait = (int)(-sample / (v->pitch > 0.01f ? v->pitch : 1)); v->pos = 0; }
    v->fresh = 1;
    v->now_l = v->now_r = 0;
    v->fade = slow;
}

static void end_voice(play *p) {
    if (p->voice >= 0) {
        voice *v = &V[p->voice];
        if (v->fresh) v->used = 0; /* never heard */
        else { v->dying = 1; v->fade = 0; v->p = NULL; }
    }
    p->voice = -1;
}

/* ---- Instruments ---- */
static instance *create(int row, instance *parent, int parent_bus, play *owner);
static int start_instance(instance *in);
static void stop_instance(instance *in, int now_);
static void end_play(play *p);

static void end_children(play *p) {
    for (int i = 0; i < PLAYS && p->children; i++)
        if (P[i].live && P[i].up == p) end_play(&P[i]);
}

static void end_play(play *p) {
    if (!p->live) return;
    end_children(p);
    end_voice(p);
    if (p->child) { p->child->owner = NULL; stop_instance(p->child, 1); p->child = NULL; }
    if (p->up) p->up->children--;
    p->live = 0;
}

static play *begin(instance *in, int row, play *up, int box, int locked, int zone, int wait) {
    const instrument_t *d = D.instrument + row;
    play *p = NULL;
    for (int i = 0; i < PLAYS && !p; i++) if (!P[i].live) p = &P[i];
    if (!p || d->kind > 3) return NULL;
    *p = (play){.d = d, .in = in, .up = up, .row = row, .live = 1, .loops = d->loops, .box = box, .locked = locked, .zone = zone, .voice = -1,
                .rel = -1, .waiting = 1, .last = -1, .seed = (uint32_t)(frand() * 16777216) * 257 + row};
    if (d->chance < 100 && frand() * 100 >= d->chance) { p->live = 0; return NULL; }
    p->delay = (d->delay[0] + (d->delay[1] - d->delay[0]) * frand()) * 0.001 + (double)wait / sample_rate;
    p->out = d->out != -1 ? d->out : up ? up->out : in->e->buses.n ? -2 : -1; /* a choice plays into the bus of the instrument that chose it */
    if (up) up->children++;
    return p;
}

static void begin_entry(play *p) {
    const instrument_t *d = p->d;
    const entry_t *e = D.entry + d->entries.at;
    int n = d->entries.n, k = 0;
    if (!n) return;
    int prev = last_entry[p->row] - 1;
    if (d->mode == 0 && p->last < 0) k = 0;
    else if (d->mode == 0) k = (p->last + 1) % n;
    else if (d->mode >= 3) k = (prev + 1) % n;
    else {
        float all = 0, r;
        for (int i = 0; i < n; i++) if (n == 1 || d->mode != 2 || i != prev) all += e[i].weight;
        r = frand() * all;
        for (int i = 0; i < n; i++) {
            if (n > 1 && d->mode == 2 && i == prev) continue;
            k = i;
            if ((r -= e[i].weight) < 0) break;
        }
    }
    p->last = k;
    last_entry[p->row] = k + 1;
    begin(p->in, e[k].row, p, p->box, p->locked, -1, 0);
}

/* A nested event is where the outer one is, and follows its parameters */
static void lead_child(play *p, instance *c) {
    owner o = {p->in, p, p->t, p->rel, p->seed};
    for (int i = 0; i < p->d->stubs.n; i++) {
        const stub_t *s = D.stub + p->d->stubs.at + i;
        if (s->row < c->e->params.n && s->row < 24) c->want[s->row] = automate(&o, p->d->props, 2000 + s->row, s->from >= 0 && s->from < 24 ? p->in->now[s->from] : s->value);
    }
    c->x = p->in->x; c->y = p->in->y; c->z = p->in->z;
}

/* The delay is over: make it sound */
static void start_play(play *p) {
    const instrument_t *d = p->d;
    p->waiting = 0;
    if (d->kind == 0) {
        voice *v = new_voice();
        if (!v) { /* all in use: something short may be missed, but what goes on must not stay silent */
            if (p->loops < 0 || p->locked) { p->waiting = 1; p->delay = 0; }
            return;
        }
        const sound_t *s = D.sound + d->what;
        double at = d->trim;
        float seek = 0;
        for (play *q = p; q; q = q->up) { owner u = {q->in, q, 0, -1, q->seed}; seek += automate(&u, q->d->props, 11, q->d->seek); }
        if (p->locked) at += voice_time(p->in, p);
        at += clampf(seek, 0, 100) * 0.01f * s->samples;
        v->s = s;
        v->p = p;
        v->loop = p->loops < 0;
        p->voice = v - V;
        if (at < 0) { v->wait = -at; at = 0; }
        if (v->loop && at >= s->samples) at = fmod(at, s->samples);
        if (at >= s->samples) { v->used = 0; p->voice = -1; return; }
        v->pos = (int64_t)(at * 4294967296.0);
        if (!prepare(s, v->pos >> 32, BLOCK, v->loop, 0)) v->ready_waits = 1;
    } else if (d->kind == 1) begin_entry(p);
    else if (d->kind == 2) { p->spawn = 0; }
    else if (d->what >= 0) {
        instance *c = create(d->what, p->in, p->out, p);
        if (!c) return;
        lead_child(p, c);
        memcpy(c->now, c->want, sizeof c->now);
        if (!start_instance(c)) { c->used = 0; return; }
        c->owner = p;
        if (p->locked) c->pos = p->in->pos - D.box[p->box].start;
        p->child = c;
    }
}

/* The instrument is no longer wanted. It ends now, or after its release. */
static void let_go(play *p, int with_event) {
    if (!p->live || p->rel >= 0) return;
    float r = release_time(p->d->props);
    p->loops = 0;
    if (p->child) stop_instance(p->child, 0);
    if (r <= 0) for (int i = 0; i < PLAYS && p->children; i++) if (P[i].live && P[i].up == p) let_go(&P[i], with_event);
    if (r > 0 || p->child || (p->children && !with_event)) p->rel = 0;
    else if (!with_event) end_play(p);
}

static void step_play(play *p, double dt) {
    const instrument_t *d = p->d;
    if (p->waiting) {
        if (p->delay >= dt) { p->delay -= dt; return; }
        double rest = p->delay;
        start_play(p);
        if (p->voice >= 0) V[p->voice].wait += (int)(rest * sample_rate);
    }
    if (p->box >= 0 && !p->up) { /* a sound that plays on its own time still fades by the cursor's place, however often that loops */
        double pos = p->in->pos, from = D.box[p->box].start, to = from + D.box[p->box].len, near = 2 * step_time * 8;
        if (pos > from - near && pos < to + near) p->at = pos < from ? from : pos > to ? to : pos;
    }
    owner o = {p->in, p, p->t, p->rel, p->seed};
    p->db = (p->up ? p->up->db : 0) + automate(&o, d->props, 0, d->volume);
    p->pitch = (p->up ? p->up->pitch : 0) + automate(&o, d->props, 1, d->pitch);
    float fade = automate(&o, d->props, 4, 1); /* fades at the ends of an instrument, and between neighbours over a parameter */
    if (fade < 1) p->db += fade > 1e-4f ? 20 * log10f(fade) : -80;
    if (d->kind == 3 && p->child) lead_child(p, p->child);
    if (d->kind == 3 && p->child) p->child->intensity = clampf(automate(&o, d->props, 3, d->intensity) * 0.01f, 0, 1);
    int alive = p->voice >= 0 || p->children > 0 || p->child || p->waiting;
    if (d->kind == 1 && !p->children && p->loops && p->rel < 0) {
        if (p->loops > 0) p->loops--;
        begin_entry(p);
        alive = p->children > 0;
    }
    if (d->kind == 2 && p->rel < 0 && p->in->state != STOPPING) {
        alive = 1;
        if ((p->spawn -= dt) <= 0) {
            p->spawn = d->low + (d->high - d->low) * frand();
            if (p->children < d->most) begin_entry(p);
        }
    }
    p->t += dt;
    if (p->rel >= 0) {
        p->rel += dt;
        float r = release_time(d->props);
        alive = p->rel <= r || p->child || (r <= 0 && p->children);
    }
    if (!alive) end_play(p);
}

/* ---- Events ---- */
static bus_rt *bus_at(instance **in, int ref, const bus_t **d) {
    if (ref >= 0) { *in = NULL; *d = D.bus + ref; return G + ref; }
    if (ref > -2 || !*in || -2 - ref >= (*in)->e->buses.n) return NULL;
    *d = D.bus + (*in)->e->buses.at - 2 - ref;
    return (*in)->bus - 2 - ref;
}

/* The bus after this one. Buses of an event end in the event's first bus, which plays into a shared bus or the parent event. */
static int bus_after(instance **in, int ref, const bus_t *d) {
    if (ref == -2 && *in && (*in)->parent) { ref = (*in)->parent_bus; *in = (*in)->parent; return ref; }
    return d->output;
}

/* Does this event play into a shared bus? Also: is one of its shared buses paused, their pitch, and the first of them */
static int passes(instance *in, int target, int *paused, float *pitch, int *first) {
    int ref = in->e->buses.n ? -2 : -1, hit = 0;
    const bus_t *d;
    bus_rt *b;
    for (int guard = 0; guard < 64 && (b = bus_at(&in, ref, &d)); guard++) {
        if (ref >= 0 && ref == target) hit = 1;
        if (ref >= 0) {
            *paused |= b->paused;
            *pitch += b->pitch;
            if (*first < 0) *first = ref;
        }
        ref = bus_after(&in, ref, d);
    }
    return hit;
}

static void copy_values(fx_rt *f, const effect_t *e) {
    for (int k = 0; k < VALUES; k++) f->v[k] = k < e->numbers.n ? D.number[e->numbers.at + k] : 0;
    f->level = e->level;
}

static void order_buses(uint8_t *turn, const bus_t *d, int n) {
    for (int i = 0; i < n; i++) if (d[i].order >= 0 && d[i].order < n) turn[d[i].order] = i;
}

static void destroy(instance *in) {
    for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in) end_play(&P[i]);
    for (int i = 0; i < INSTANCES; i++) if (I[i].used && I[i].parent == in) { I[i].owner = NULL; stop_instance(&I[i], 1); }
    if (in->owner) { in->owner->child = NULL; in->owner = NULL; }
    if (in->fx) for (int i = 0; i < in->e->effects.n; i++) free(in->fx[i].mem);
    if (in->bus) for (int i = 0; i < in->e->buses.n; i++) if (in->bus[i].buf) mix_used[(in->bus[i].buf - mix[0]) / (N * 2)] = 0;
    free(in->bus); free(in->fx); free(in->turn); free(in->fired);
    in->bus = NULL; in->fx = NULL; in->turn = in->fired = NULL;
    in->state = STOPPED;
    if (in->e->snapshot >= 0) dirty = 1;
}

static instance *create(int row, instance *parent, int parent_bus, play *owner_) {
    const event_t *e = D.event + row;
    for (int i = 0; i < INSTANCES; i++) {
        instance *in = &I[i];
        if (in->used) continue;
        int generation = in->generation + 1;
        memset(in, 0, sizeof *in);
        in->used = 1;
        in->generation = generation & 0xfffff;
        in->e = e; in->row = row;
        in->parent = parent; in->parent_bus = parent_bus; in->owner = owner_;
        in->depth = parent ? parent->depth + 1 : 0;
        in->state = STOPPED;
        in->from_ms = -1;
        in->shared = -1;
        in->volume = in->pitch = in->intensity = 1;
        in->released = parent != NULL;
        for (int k = 0; k < e->params.n && k < 24; k++) in->want[k] = in->now[k] = D.param[e->params.at + k].def;
        return in;
    }
    return NULL;
}

static int start_instance(instance *in) { /* room for its buses and effects, then the first step does the rest */
    const event_t *e = in->e;
    in->bus = calloc(e->buses.n + 1, sizeof *in->bus);
    in->fx = calloc(e->effects.n + 1, sizeof *in->fx);
    in->turn = calloc(e->buses.n + 1, 1);
    in->fired = calloc(e->zones.n + 1, 1);
    if (!in->bus || !in->fx || !in->turn || !in->fired) { destroy(in); return 0; }
    order_buses(in->turn, D.bus + e->buses.at, e->buses.n);
    in->rel = -1;
    in->t = in->tail = 0;
    in->hold = in->begun = in->cues = in->resume = in->silent = 0;
    in->region = -1;
    in->order = ++started;
    in->seed = (uint32_t)(frand() * 16777216) * 131 + in->row;
    in->end = e->end;
    for (int i = 0; i < e->jumps.n; i++) {
        const jump_t *j = D.jump + e->jumps.at + i;
        if (j->loop && j->start > in->end) in->end = j->start;
    }
    in->state = PLAYING;
    if (e->snapshot >= 0) dirty = 1;
    return 1;
}

static void stop_instance(instance *in, int now_) {
    if (in->state == STOPPED) return;
    if (now_) {
        destroy(in);
        if (in->released) in->used = 0;
        return;
    }
    if (in->state == STOPPING) return;
    in->state = STOPPING;
    in->rel = 0;
    float r = 0, x;
    for (int i = 0; i < in->e->buses.n; i++) if ((x = release_time(D.bus[in->e->buses.at + i].props)) > r) r = x;
    if (in->e->snapshot >= 0 && (x = release_time(D.snapshot[in->e->snapshot].props)) > r) r = x;
    in->tail = r;
    for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in && !P[i].up) let_go(&P[i], r > 0);
}

static int holds(instance *in, list conditions) {
    for (int i = 0; i < conditions.n; i++) {
        const condition_t *c = D.condition + conditions.at + i;
        float v = in->now[c->par];
        if (v < c->low - 1e-4f || v > c->high + 1e-4f) return 0;
    }
    return 1;
}

static double next_beat(instance *in, const jump_t *j, double t) { /* bars only: the game uses nothing else */
    if (j->unit != 1) return t;
    const tempo_t *m = NULL;
    for (int i = 0; i < in->e->tempo.n; i++) if (D.tempo[in->e->tempo.at + i].at <= t || !m) m = D.tempo + in->e->tempo.at + i;
    double bpm = m ? m->bpm : 120, bar = 60 / bpm * 48000 * (m ? m->top * 4.0 / m->bottom : 4) * (j->times > 0 ? j->times : 1), from = m ? m->at : 0;
    return from + ceil((t - from) / bar - 1e-6) * bar;
}

/* Has it nothing left to sound? The next step removes it. Many loops end exactly where their sounds do, so a jump often finds such ones. */
static int over(const play *p) {
    if (p->waiting || p->voice >= 0 || p->child || p->d->kind == 2 || (p->d->kind == 1 && p->loops)) return 0;
    for (int i = 0; i < PLAYS && p->children; i++) if (P[i].live && P[i].up == p && !over(&P[i])) return 0;
    return 1;
}

/* Start what begins between two moments of the timeline */
static play *active_box(instance *in, int box) {
    for (int i = 0; i < PLAYS; i++)
        if (P[i].live && P[i].in == in && !P[i].up && P[i].box == box && P[i].rel < 0 && !P[i].left && !over(&P[i])) return &P[i];
    return NULL;
}

static void enter(instance *in, double step, double a, double b, float speed) { /* step: where this mixer step began, for the delay */
    for (int which = 0; which < 2; which++) {
        list l = which ? in->e->locked : in->e->boxes;
        for (int i = l.at; i < l.at + l.n; i++)
            if (D.box[i].start >= a && D.box[i].start < b && (which || !active_box(in, i))) /* after a jump, one may be going on */
                begin(in, D.box[i].row, NULL, i, which, -1, which ? 0 : (int)((D.box[i].start - step) * (sample_rate / 48000.0) / speed));
    }
}

static void seek_children(play *p, instance *in, int slow) {
    if (p->voice >= 0) {
        double at = voice_time(in, p) + p->d->trim;
        const sound_t *s = V[p->voice].s;
        if (V[p->voice].loop) at = at < 0 ? at : fmod(at, s->samples);
        if (at >= s->samples) { end_voice(p); return; }
        seek_voice(&V[p->voice], at, slow);
    }
    if (p->child) p->child->pos = in->pos - D.box[p->box].start;
    for (int i = 0; i < PLAYS && p->children; i++) if (P[i].live && P[i].up == p) seek_children(&P[i], in, slow);
}

/* The timeline moved to `to`, or a little before it. What plays on its own time goes on if its box is there too. */
static void moved(instance *in, double to, int slow) {
    for (int i = 0; i < PLAYS; i++) {
        play *p = &P[i];
        if (!p->live || p->in != in || p->up || p->box < 0) continue;
        const box_t *b = D.box + p->box;
        double at = p->locked ? in->pos : to;
        int inside = (p->locked ? at > b->start : at >= b->start) && at < (double)b->start + b->len; /* at its start, enter() begins it anew */
        if (inside && p->locked) seek_children(p, in, slow);
        else if (!inside) {
            p->left = 1;
            if (p->locked || p->loops < 0 || p->d->flags & 1 || p->d->kind >= 2) let_go(p, 0);
        }
    }
    for (int which = 0; which < 2; which++) {
        list l = which ? in->e->locked : in->e->boxes;
        for (int i = l.at; i < l.at + l.n; i++)
            if (D.box[i].start < to && to < (double)D.box[i].start + D.box[i].len && !active_box(in, i)) begin(in, D.box[i].row, NULL, i, which, -1, 0);
    }
}

static int fresh_waits(instance *in) { /* do sounds that are about to start still wait for the card? */
    int waits = 0;
    for (int i = 0; i < VOICES; i++) {
        voice *v = &V[i];
        if (!v->used || !v->p || v->p->in != in || !v->ready_waits) continue;
        if (prepare(v->s, v->pos >> 32, BLOCK, v->loop, 0)) v->ready_waits = 0;
        else waits = 1;
    }
    return waits;
}

static void step_instance(instance *in) {
    const event_t *e = in->e;
    int paused = in->paused;
    if (in->parent) paused |= in->parent->silent == 1;
    float bent = 0;
    in->shared = -1;
    passes(in, -1, &paused, &bent, &in->shared);
    paused = paused != 0;
    in->silent = paused;
    if (paused) return;
    if (fresh_waits(in)) {
        stat_.waits++;
        if (++in->hold < sample_rate / N * 3 / 2) { in->silent = 2; return; }
        for (int i = 0; i < VOICES; i++) if (V[i].used && V[i].p && V[i].p->in == in) V[i].ready_waits = 0;
    }
    in->hold = 0;
    double dt = (double)N / sample_rate;
    owner o = {in, NULL, in->t, in->rel, in->seed};
    for (int k = 0; k < e->params.n && k < 24; k++) {
        const param_t *p = D.param + e->params.at + k;
        float w = in->want[k];
        if (p->type == 1) {
            float dx = in->x - listener[0], dy = in->y - listener[1], dz = in->z - listener[2];
            w = sqrtf(dx * dx + dy * dy + dz * dz);
        }
        w = clampf(automate(&o, p->props, 2, w), p->low, p->high);
        float d = w - in->now[k], most = (d > 0 ? p->up : p->down) * dt;
        in->now[k] = most <= 0 || !in->begun || fabsf(d) <= most ? w : in->now[k] + (d > 0 ? most : -most);
    }
    if (e->snapshot >= 0) {
        const snapshot_t *s = D.snapshot + e->snapshot;
        float v = clampf(automate(&o, s->props, 3, s->intensity) * 0.01f, 0, 1);
        in->strength = v * in->intensity; /* a snapshot's strength now */
        dirty = 1;
    }
    float speed = in->pitch * (in->owner ? powf(2, in->owner->pitch / 12) : 1);
    if (e->buses.n) speed *= powf(2, automate(&o, D.bus[e->buses.at + (e->buses.n > 1)].props, 1, D.bus[e->buses.at + (e->buses.n > 1)].pitch) / 12);
    if (bent) speed *= powf(2, bent / 12);
    speed = clampf(speed, 0.01f, 8);
    double move = step_time * (double)speed;
    if (in->state != STOPPING && !in->resume) {
        /* zones of parameters */
        for (int i = e->zones.at; i < e->zones.at + e->zones.n; i++) {
            const zone_t *z = D.zone + i;
            float v = in->now[z->par];
            int inside = v >= z->start - 1e-5f && (v < z->start + z->len || v <= z->start + 1e-5f);
            play *active = NULL;
            for (int k = 0; k < PLAYS; k++) if (P[k].live && P[k].in == in && P[k].zone == i && P[k].rel < 0) active = &P[k];
            uint8_t *fired = in->fired + i - e->zones.at;
            if (inside && !*fired) { begin(in, z->row, NULL, -1, 0, i, 0); *fired = 1; }
            else if (!inside) { /* a sound that ended starts again only once the value has left and come back */
                *fired = 0;
                if (active && (D.instrument[z->row].loops < 0 || D.instrument[z->row].flags & 1 || D.instrument[z->row].kind >= 2)) let_go(active, 0);
            }
        }
        if (!in->begun) moved(in, in->pos, 0);
        /* jumps */
        double a = in->pos, b = a + move, from = a; /* from: what lies before it has been dealt with */
        for (int i = e->sustain.at; i < e->sustain.at + e->sustain.n; i++)
            if (D.sustain[i] >= a && D.sustain[i] < b && !in->cues) { b = a; move = 0; }
            else if (D.sustain[i] >= a && D.sustain[i] < b) in->cues--;
        int in_region = 0, hops = 0;
        for (int i = e->jumps.at; i < e->jumps.at + e->jumps.n; i++) { /* sorted by priority */
            const jump_t *j = D.jump + i;
            int region = j->end > j->start;
            if (region ? b <= j->start || from >= j->end : j->start < from - 24000 || j->start >= b + 48000 * 3) continue;
            if (region) in_region |= in->region == i;
            double at = region ? next_beat(in, j, from > j->start ? from : j->start) : j->start;
            if (at >= b + 1 || at < from) {
                /* soon: have the sound at the destination ready */
                if (at >= b && at < b + 48000 * 2.5 && holds(in, j->conditions))
                    for (int k = 0; k < PLAYS; k++)
                        if (P[k].live && P[k].in == in && P[k].locked && P[k].voice >= 0) {
                            const sound_t *s = V[P[k].voice].s;
                            double to = (j->to - (double)D.box[P[k].box].start) * (sample_rate / 48000.0) + P[k].d->trim;
                            if (to >= 0 && (to < s->samples || V[P[k].voice].loop)) prepare(s, (int64_t)to % s->samples, 24000, 1, 5);
                        }
                continue;
            }
            if (at >= b || (region && in->region == i) || !holds(in, j->conditions) || (j->chance < 100 && frand() * 100 >= j->chance)) continue;
            enter(in, a, from, at, speed);
            in->pos = j->to - (at - a);
            in->region = region && j->to >= j->start && j->to < j->end ? i : -1;
            in_region = 1;
            moved(in, j->to, j->length > 0 ? (int)fmin(j->length / (double)step_time, 250) : 0);
            a = in->pos; b = a + move; from = j->to;
            if (++hops == 8) break;
            i = e->jumps.at - 1; /* another jump may begin right where this one ends: the voices choose what to say that way */
        }
        if (!in_region) in->region = -1;
        enter(in, a, from, b, speed);
        /* leave boxes that end; keep locked sounds in step with the timeline */
        for (int i = 0; i < PLAYS; i++) {
            play *p = &P[i];
            if (!p->live || p->in != in || p->box < 0) continue;
            const box_t *x = D.box + p->box;
            if (p->up || a < (double)x->start + x->len) continue;
            p->left = 1;
            if (p->locked || p->loops < 0 || p->d->flags & 1 || p->d->kind >= 2) let_go(p, 0);
        }
    }
    in->begun = 1;
    if (!in->resume) for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in && !P[i].up) step_play(&P[i], dt);
    if (!in->resume) for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in && P[i].up && !P[i].up->up) step_play(&P[i], dt);
    if (!in->resume) for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in && P[i].up && P[i].up->up) step_play(&P[i], dt);
    if (fresh_waits(in)) { in->silent = 2; in->resume = 1; return; } /* begin together, once all of them are here */
    in->resume = 0;
    for (int i = 0; i < PLAYS; i++) {
        play *p = &P[i];
        if (!p->live || p->in != in || p->voice < 0) continue;
        voice *v = &V[p->voice];
        float semitones = p->pitch;
        v->pitch = clampf(speed * (semitones ? powf(2, semitones / 12) : 1), 0.02f, 6);
        if (p->locked && !semitones && !v->fresh) {
            double want = voice_time(in, p) + p->d->trim, have = v->pos / 4294967296.0;
            if (v->loop) want = fmod(want, v->s->samples);
            if (fabs(want - have) > 96 && fabs(want - have) < v->s->samples - 96 && want >= 0) seek_children(p, in, 0);
        }
    }
    in->pos += move;
    in->t += dt;
    int plays = 0, tails = 0;
    for (int i = 0; i < PLAYS; i++) plays += P[i].live && P[i].in == in;
    for (int i = 0; i < e->buses.n; i++) tails |= in->bus[i].tail > 0;
    if (in->rel >= 0) {
        in->rel += dt;
        if (in->rel > in->tail) {
            for (int i = 0; i < PLAYS; i++) if (P[i].live && P[i].in == in && !P[i].up && P[i].rel < 0) end_play(&P[i]);
            plays = 0;
            for (int i = 0; i < PLAYS; i++) plays += P[i].live && P[i].in == in;
            if (!plays && !tails) { destroy(in); if (in->released) in->used = 0; }
        }
    } else if (!plays && !tails && in->pos > in->end && !(e->snapshot >= 0)) {
        destroy(in);
        if (in->released) in->used = 0;
    }
}

/* ---- Mixer: what each bus and effect does in this step ---- */
#define TOP (sample_rate * 0.46875f) /* filters above this change nothing that can be heard */
static int ready_effect(const effect_t *e, fx_rt *f) {
    const float *v = f->v;
    switch (e->kind) {
    case E_LOWPASS: return v[0] < TOP;
    case E_HIGHPASS: return v[0] > 21;
    case E_EQ:
        for (int b = 0; b < 5; b++) {
            int t = (int)v[b * 4];
            if ((t >= 1 && t <= 3 && v[b * 4 + 1] < TOP) || (t >= 4 && t <= 6 && v[b * 4 + 1] > 21) || (t >= 7 && t <= 9 && fabsf(v[b * 4 + 3]) > 0.1f)) return 1;
        }
        return 0;
    case E_COMPRESSOR: case E_ECHO: case E_THREE: case E_DISTORTION: case E_SIDECHAIN: return 1;
    case E_REVERB: return v[11] > SILENCE;
    case E_SEND: return f->level > SILENCE;
    }
    return 0;
}

static void set_bus(instance *in, bus_rt *b, const bus_t *d, fx_rt *fx, int first) {
    owner o = {in, NULL, in ? in->t : 0, in ? in->rel : -1, in ? in->seed : 0};
    float g = amp(in ? automate(&o, d->props, 0, d->volume) : b->db), l = g, r = g;
    b->needs = 0;
    for (int part = 0; part < 2; part++) {
        list q = part ? d->post : d->pre;
        for (int i = q.at; i < q.at + q.n; i++) {
            const effect_t *e = D.effect + i;
            fx_rt *f = fx + i - first;
            if (in) {
                copy_values(f, e);
                for (int k = 0; k < e->props.n; k++) {
                    int x = D.property[e->props.at + k].index;
                    if (x == 0 && e->kind == E_SEND) f->level = automate(&o, e->props, 0, f->level);
                    else if (x >= 1000 && x < 1000 + VALUES) f->v[x - 1000] = automate(&o, e->props, x, f->v[x - 1000]);
                }
            }
            if (e->kind == E_PAN && in) {
                float p = 0, a = 1;
                if ((int)f->v[0] == 1) p = f->v[1] * 0.01f;
                else if ((int)f->v[0] == 2) {
                    float dx = in->x - listener[0], dy = in->y - listener[1], dz = in->z - listener[2], dist = sqrtf(dx * dx + dy * dy + dz * dz);
                    float lo = f->v[12], hi = f->v[13], t = hi > lo ? clampf((hi - dist) / (hi - lo), 0, 1) : dist <= hi;
                    a = (int)f->v[11] == 1 ? t : (int)f->v[11] >= 2 ? lo / fmaxf(dist, fmaxf(lo, 1)) : t * t;
                    p = clampf(atan2f(dx, fabsf(dz) > 1 ? fabsf(dz) : 1) * 1.6f, -1, 1);
                }
                l *= a * (p > 0 ? 1 - p * 0.8f : 1);
                r *= a * (p < 0 ? 1 + p * 0.8f : 1);
            }
            int on = ready_effect(e, f);
            if (on && !f->active) f->last = 0;
            f->active = on;
            b->needs |= on;
        }
    }
    if (!in) {
        float u = b->mute ? 0 : b->volume;
        for (int k = 0; k < vcas; k++) if (d->vca >> k & 1) u *= vca_volume[k];
        l *= u; r *= u;
    } else if (d == D.bus + in->e->buses.at) { l *= in->volume; r *= in->volume; if (in->owner) { float u = amp(in->owner->db); l *= u; r *= u; } }
    b->l = l; b->r = r;
}

static int by_strength(const void *a, const void *b) {
    const instance *x = *(instance *const *)a, *y = *(instance *const *)b;
    int p = D.snapshot[y->e->snapshot].priority - D.snapshot[x->e->snapshot].priority;
    return p ? p : x->generation - y->generation;
}

static void shared_buses(void) { /* base values, then every active snapshot over them */
    instance *list_[INSTANCES];
    int n = 0;
    for (int i = 0; i < globals; i++) { G[i].db = D.bus[i].volume; G[i].pitch = D.bus[i].pitch; }
    for (int i = 0; i < global_effects; i++) copy_values(GF + i, D.effect + i);
    dirty = 0;
    for (int i = 0; i < INSTANCES; i++)
        if (I[i].used && I[i].e->snapshot >= 0 && (I[i].state == PLAYING || I[i].state == STOPPING) && I[i].begun) { list_[n++] = &I[i]; dirty = 1; }
    qsort(list_, n, sizeof *list_, by_strength);
    for (int i = 0; i < n; i++) {
        const snapshot_t *s = D.snapshot + list_[i]->e->snapshot;
        float k = clampf(list_[i]->strength, 0, 1);
        for (int c = s->changes.at; k > 0 && c < s->changes.at + s->changes.n; c++) {
            const change_t *h = D.change + c;
            float *v = h->what == 0 ? (h->index == 0 ? &G[h->row].db : h->index == 1 ? &G[h->row].pitch : NULL)
                     : h->index == 0 ? &GF[h->row].level : h->index >= 1000 && h->index < 1000 + VALUES ? &GF[h->row].v[h->index - 1000] : NULL;
            if (!v) continue;
            int volume = h->index == 0, frequency = *v > 0 && h->value > 0 && (*v > 1000 || h->value > 1000);
            *v = frequency ? *v * powf(h->value / *v, k) : between(*v, h->value, k, volume);
        }
    }
    for (int i = 0; i < globals; i++) set_bus(NULL, G + i, D.bus + i, GF, 0);
}

/* Follow a bus towards the output, up to the first one that has work to do */
static int routed; /* which bus route() found, as in voice.target */
static float *route(instance *in, int ref, float *l, float *r) {
    const bus_t *d;
    bus_rt *b;
    for (int guard = 0; guard < 64 && (b = bus_at(&in, ref, &d)); guard++) {
        if (b->needs) {
            if (!b->buf) {
                int i = 0;
                while (i < BUFFERS && mix_used[i]) i++;
                if (i < BUFFERS) { mix_used[i] = 1; b->buf = mix[i]; memset(mix[i], 0, sizeof mix[i]); }
            }
            if (b->buf) { routed = ref >= 0 ? ref : -2; return b->buf; }
        }
        *l *= b->l; *r *= b->r;
        if (*l + *r < 1e-5f) return NULL;
        ref = bus_after(&in, ref, d);
    }
    routed = -1;
    return master;
}

/* ---- Effects ---- */
static void biquad(float *x, float *z, int type, float f, float q, float db) { /* 1 low pass, 4 high pass, 7 low shelf, 8 high shelf, 9 peak */
    float w = 2 * (float)M_PI * clampf(f, 15, TOP) / sample_rate, s = sinf(w), c = cosf(w), a = s / (2 * fmaxf(q, 0.1f)), A = powf(10, db / 40), b0, b1, b2, a0, a1, a2;
    if (type == 1) { b1 = 1 - c; b0 = b2 = b1 / 2; a0 = 1 + a; a1 = -2 * c; a2 = 1 - a; }
    else if (type == 4) { b1 = -1 - c; b0 = b2 = -b1 / 2; a0 = 1 + a; a1 = -2 * c; a2 = 1 - a; }
    else if (type == 9) { b0 = 1 + a * A; b1 = a1 = -2 * c; b2 = 1 - a * A; a0 = 1 + a / A; a2 = 1 - a / A; }
    else {
        float k = type == 7 ? 1 : -1, t = 2 * sqrtf(A) * s * 0.70710678f;
        b0 = A * (A + 1 - k * (A - 1) * c + t); b1 = 2 * k * A * (A - 1 - k * (A + 1) * c); b2 = A * (A + 1 - k * (A - 1) * c - t);
        a0 = A + 1 + k * (A - 1) * c + t; a1 = -2 * k * (A - 1 + k * (A + 1) * c); a2 = A + 1 + k * (A - 1) * c - t;
    }
    a0 = 1 / a0; b0 *= a0; b1 *= a0; b2 *= a0; a1 *= a0; a2 *= a0;
    for (int ch = 0; ch < 2; ch++, z += 2) {
        float z0 = z[0], z1 = z[1];
        for (int i = ch; i < N * 2; i += 2) {
            float in = x[i], out = b0 * in + z0;
            z0 = b1 * in - a1 * out + z1;
            z1 = b2 * in - a2 * out;
            x[i] = out;
        }
        z[0] = fabsf(z0) < 1e-15f ? 0 : z0; z[1] = fabsf(z1) < 1e-15f ? 0 : z1;
    }
}

enum { ECHO_ROOM = MOST_RATE * 3 / 2, PRE_ROOM = 4096 };
static const int combs[6] = {809, 862, 926, 983, 1031, 1081}, passes_[2] = {403, 320};

static void reverb(float *x, fx_rt *f) {
    enum { COMB = 1100, PASS = 430 };
    const float *v = f->v;
    if (!f->mem) f->mem = calloc(PRE_ROOM + 12 * (COMB + 1) + 4 * PASS + 4, sizeof(float));
    if (!f->mem) return;
    float *pre = f->mem, *comb = pre + PRE_ROOM, *low = comb + 12 * COMB, *pass = low + 12, *cut = pass + 4 * PASS;
    float wet = amp(v[11]), dry = amp(v[12]), damp = clampf((100 - v[4]) * 0.006f, 0.02f, 0.6f), k = 1 - expf(-2 * (float)M_PI * clampf(v[9], 200, TOP) / sample_rate);
    int delay = (int)clampf(v[2] * sample_rate / 1000, 1, PRE_ROOM - N - 1), start = f->pos;
    float in[N], out[2][N];
    memset(out, 0, sizeof out);
    for (int i = 0; i < N; i++) {
        pre[(start + i) & (PRE_ROOM - 1)] = (x[i * 2] + x[i * 2 + 1]) * 0.5f;
        in[i] = pre[(start + i - delay) & (PRE_ROOM - 1)];
    }
    for (int c = 0; c < 12; c++) {
        int side = c / 6, len = combs[c % 6] + side * 17, p = start % len;
        float *b = comb + c * COMB, g = powf(10, -3.f * len / sample_rate / clampf(v[0] * 0.001f, 0.1f, 20)), scale = sqrtf((1 - g * g) / 6), y = low[c];
        for (int i = 0; i < N; i++) {
            float o = b[p];
            y = o + (y - o) * damp;
            b[p] = in[i] + y * g;
            out[side][i] += o * scale;
            if (++p == len) p = 0;
        }
        low[c] = fabsf(y) < 1e-12f ? 0 : y;
    }
    for (int c = 0; c < 4; c++) {
        int side = c / 2, len = passes_[c % 2] + side * 17, p = start % len;
        float *b = pass + c * PASS;
        for (int i = 0; i < N; i++) {
            float o = b[p], a = out[side][i] + o * 0.5f;
            b[p] = a;
            out[side][i] = o - a * 0.5f;
            if (++p == len) p = 0;
        }
    }
    for (int side = 0; side < 2; side++) {
        float y = cut[side];
        for (int i = 0; i < N; i++) {
            y += (out[side][i] - y) * k;
            x[i * 2 + side] = x[i * 2 + side] * dry + y * wet;
        }
        cut[side] = fabsf(y) < 1e-12f ? 0 : y;
    }
    f->pos = (start + N) & 0x3fffffff;
}

static void echo(float *x, fx_rt *f) {
    if (!f->mem) f->mem = calloc(ECHO_ROOM * 2, sizeof(float));
    if (!f->mem) return;
    int len = (int)clampf(f->v[0] * sample_rate / 1000, N, ECHO_ROOM), p = f->pos % len;
    float back = clampf(f->v[1] * 0.01f, 0, 0.95f), dry = amp(f->v[2]), wet = amp(f->v[3]);
    for (int i = 0; i < N * 2; i += 2) {
        for (int c = 0; c < 2; c++) {
            float o = f->mem[p * 2 + c];
            f->mem[p * 2 + c] = fabsf(o) < 1e-12f ? x[i + c] : x[i + c] + o * back;
            x[i + c] = x[i + c] * dry + o * wet;
        }
        if (++p == len) p = 0;
    }
    f->pos = p;
}

static void compress(float *x, fx_rt *f, int from_side) {
    const float *v = f->v;
    float up = expf(-32.f / sample_rate / fmaxf(v[2] * 0.001f, 1e-4f)), down = expf(-32.f / sample_rate / fmaxf(v[3] * 0.001f, 1e-3f)), slope = 1 - 1 / fmaxf(v[1], 1), make = v[4];
    float g = f->last ? f->set[0] : 1;
    for (int i = 0; i < N * 2; i += 64) {
        float peak = from_side ? f->side : 0;
        if (!from_side) for (int k = i; k < i + 64; k++) peak = fmaxf(peak, fabsf(x[k]));
        float over = peak > 1e-5f ? fmaxf(20 * log10f(peak) - v[0], 0) : 0, k = over > f->env ? up : down;
        f->env = over + (f->env - over) * k;
        float to = amp(make - f->env * slope), d = (to - g) / 32;
        for (int j = i; j < i + 64; j += 2) { g += d; x[j] *= g; x[j + 1] *= g; }
        g = to;
    }
    f->set[0] = g;
    f->last = 1;
    f->side = 0;
}

static int has_side; /* set per compressor row: another bus drives it */
static uint8_t *driven;

/* Work for one effect; returns how many steps its sound can go on after the input ends */
static int run_effect(instance *in, int row, fx_rt *f, float *x) {
    const effect_t *e = D.effect + row;
    const float *v = f->v;
    if (e->kind <= E_EQ || e->kind == E_THREE) {
        if (!f->mem) f->mem = calloc(5 * 4 * 4, sizeof(float));
        if (!f->mem) return 0;
    }
    switch (e->kind) {
    case E_LOWPASS: biquad(x, f->mem, 1, v[0], 0.707f, 0); return 0;
    case E_HIGHPASS: biquad(x, f->mem, 4, v[0], 0.707f, 0); return 0;
    case E_EQ:
        for (int b = 0; b < 5; b++) {
            int t = (int)v[b * 4];
            float hz = v[b * 4 + 1], q = v[b * 4 + 2], db = v[b * 4 + 3], *z = f->mem + b * 16;
            if (t >= 1 && t <= 3) { if (hz < TOP) for (int k = 0; k < 1 << (t - 1); k++) biquad(x, z + k * 4, 1, hz, q, 0); }
            else if (t >= 4 && t <= 6) { if (hz > 21) for (int k = 0; k < 1 << (t - 4); k++) biquad(x, z + k * 4, 4, hz, q, 0); }
            else if (t >= 7 && t <= 9 && fabsf(db) > 0.1f) biquad(x, z, t, hz, q, db);
        }
        return 0;
    case E_THREE: {
        float g = amp(v[1]);
        biquad(x, f->mem, 7, v[3], 0.707f, v[0] - v[1]);
        biquad(x, f->mem + 16, 8, v[4], 0.707f, v[2] - v[1]);
        for (int i = 0; i < N * 2; i++) x[i] *= g;
        return 0;
    }
    case E_COMPRESSOR: has_side = driven[row]; compress(x, f, has_side); return 0;
    case E_REVERB: reverb(x, f); return (int)(clampf(v[0] * 0.001f, 0.1f, 20) * sample_rate / N) + 20;
    case E_ECHO: {
        echo(x, f);
        float back = clampf(v[1] * 0.01f, 0.01f, 0.95f);
        return amp(v[3]) > 0 ? (int)(v[0] * sample_rate / 1000 / N * (1 + 3 / -log10f(back))) : 0;
    }
    case E_DISTORTION: {
        float k = 2 * clampf(v[0], 0, 0.98f) / (1 - clampf(v[0], 0, 0.98f));
        for (int i = 0; i < N * 2; i++) x[i] = (1 + k) * x[i] / (1 + k * fabsf(x[i]));
        return 0;
    }
    case E_SEND: {
        float l = amp(f->level), r = l, *to = route(in, e->target, &l, &r);
        if (to && to != x) for (int i = 0; i < N * 2; i += 2) { to[i] += x[i] * l; to[i + 1] += x[i + 1] * r; }
        return 0;
    }
    case E_SIDECHAIN: {
        float peak = 0;
        for (int i = 0; i < N * 2; i++) peak = fmaxf(peak, fabsf(x[i]));
        for (int i = 0; i < e->side.n; i++) {
            int t = (int)D.number[e->side.at + i];
            fx_rt *to = t < global_effects ? GF + t : in && t >= in->e->effects.at && t < in->e->effects.at + in->e->effects.n ? in->fx + t - in->e->effects.at : NULL;
            if (to && peak > to->side) to->side = peak;
        }
        return 0;
    }
    }
    return 0;
}

static void ramp_add(float *to, const float *x, float l, float r, float l1, float r1) {
    float dl = (l1 - l) / N, dr = (r1 - r) / N;
    for (int i = 0; i < N; i++) {
        to[i * 2] += x[i * 2] * (l + dl * i);
        to[i * 2 + 1] += x[i * 2 + 1] * (r + dr * i);
    }
}

static void run_bus(instance *in, bus_rt *b, const bus_t *d, fx_rt *fx, int first, int ref) {
    static float silence[N * 2];
    int fed = b->buf != NULL, tail = 0, i = 0;
    if (!fed && (!b->needs || b->tail <= 0)) { b->tail = 0; return; }
    float *x = b->buf;
    if (!x) { /* only the rest of a reverb or an echo */
        memset(silence, 0, sizeof silence);
        x = silence;
    }
    for (i = d->pre.at; i < d->pre.at + d->pre.n; i++) if (fx[i - first].active) { int t = run_effect(in, i, fx + i - first, x); if (t > tail) tail = t; }
    float l = b->l, r = b->r, l0 = b->started ? b->now_l : l, r0 = b->started ? b->now_r : r;
    b->now_l = l; b->now_r = r; b->started = 1;
    int post = 0;
    for (i = d->post.at; i < d->post.at + d->post.n; i++) post |= fx[i - first].active;
    if (post) {
        float dl = (l - l0) / N, dr = (r - r0) / N;
        for (int k = 0; k < N; k++) { x[k * 2] *= l0 + dl * k; x[k * 2 + 1] *= r0 + dr * k; }
        for (i = d->post.at; i < d->post.at + d->post.n; i++) if (fx[i - first].active) { int t = run_effect(in, i, fx + i - first, x); if (t > tail) tail = t; }
        l = r = l0 = r0 = 1;
    }
    instance *to_in = in;
    float gl = 1, gr = 1, *to = route(to_in, bus_after(&to_in, ref, d), &gl, &gr);
    if (to && to != x) ramp_add(to, x, l0 * gl, r0 * gr, l * gl, r * gr);
    if (b->buf) { mix_used[(b->buf - mix[0]) / (N * 2)] = 0; b->buf = NULL; }
    b->tail = fed ? tail : b->tail - 1;
}

/* ---- One step of sound ---- */
static void mix_voice(voice *v, float *to, float l1, float r1) {
    float x[N * 2];
    const int16_t *b[2];
    int64_t rate = (int64_t)(v->pitch * 4294967296.0), pos = v->pos, end = (int64_t)v->s->samples << 32;
    int i = v->wait < N ? v->wait : N, stereo = v->s->original == 2, done = 0;
    v->wait -= i;
    if (rate > 4290000000 && rate < 4300000000) rate = (int64_t)1 << 32;
    memset(x, 0, i * 2 * sizeof *x);
    while (i < N) {
        if (pos >= end) {
            if (!v->loop) { memset(x + i * 2, 0, (N - i) * 2 * sizeof *x); done = 1; break; }
            pos -= end;
            if (pos >= end) pos = 0;
        }
        int at = pos >> 32, k = at / BLOCK, o = at - k * BLOCK, last = v->s->samples - k * BLOCK;
        if (last > BLOCK) last = BLOCK;
        fetch(v, k, b);
        if (rate == (int64_t)1 << 32) { /* no pitch change: copy (the part of a sample left over is too short to hear) */
            int n = last - o < N - i ? last - o : N - i;
            const int16_t *p = b[0] + o, *q = b[1] + o;
            for (int j = 0; j < n; j++) { x[(i + j) * 2] = p[j]; x[(i + j) * 2 + 1] = q[j]; }
            i += n;
            pos += (int64_t)n << 32;
            continue;
        }
        const int16_t *p = b[0], *q = b[1];
        while (i < N && o + 1 < last) {
            float f = (uint32_t)pos * (1 / 4294967296.f);
            x[i * 2] = p[o] + (p[o + 1] - p[o]) * f;
            x[i * 2 + 1] = q[o] + (q[o + 1] - q[o]) * f;
            i++;
            pos += rate;
            o = (int)(pos >> 32) - k * BLOCK;
        }
        if (i < N && o < last) { /* the next sample is in the next block, or at the start of the loop */
            float f = (uint32_t)pos * (1 / 4294967296.f), a = p[o], c = q[o], a1 = 0, c1 = 0;
            int next = k * BLOCK + o + 1;
            if (next >= v->s->samples) next = v->loop ? 0 : -1;
            if (next >= 0) { fetch(v, next / BLOCK, b); a1 = b[0][next % BLOCK]; c1 = b[1][next % BLOCK]; }
            x[i * 2] = a + (a1 - a) * f;
            x[i * 2 + 1] = c + (c1 - c) * f;
            i++;
            pos += rate;
        }
    }
    v->pos = pos;
    float g = (stereo ? 1 : 0.70710678f) / 32768;
    if (to) ramp_add(to, x, v->now_l * g, v->now_r * g, l1 * g, r1 * g);
    v->now_l = l1; v->now_r = r1;
    if (done) {
        if (v->p) v->p->voice = -1;
        v->used = 0;
    }
}

static int strongest(const void *a, const void *b) {
    const voice *x = &V[*(const int *)a], *y = &V[*(const int *)b];
    float d = y->l + y->r + y->now_l + y->now_r - x->l - x->r - x->now_l - x->now_r;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

/* Do what the game asked for since the last step. Only this thread changes what sounds, so mixing needs no lock. */
static void obey(instance *in) {
    if (in->command) { /* a paused event would never finish its fade, and its snapshots would stay */
        stop_instance(in, in->command == 2 || in->paused);
        in->command = 0;
    }
    if (!in->used) return;
    if (in->start && in->ready) {
        instance *old = NULL;
        int n = 0;
        in->start = in->ready = 0;
        if (in->state != STOPPED) destroy(in);
        for (int i = 0; i < INSTANCES; i++)
            if (I[i].used && I[i].row == in->row && &I[i] != in && I[i].state == PLAYING) { n++; if (!old || I[i].order < old->order) old = &I[i]; }
        if (n >= in->e->most && old && in->e->snapshot < 0) stop_instance(old, 0);
        in->pos = in->from_ms >= 0 ? in->from_ms * 48.0 : 0;
        in->from_ms = -1;
        start_instance(in);
    }
    if (in->from_ms >= 0 && in->state == PLAYING) { in->pos = in->from_ms * 48.0; in->from_ms = -1; moved(in, in->pos, 0); }
    if (in->released && in->state == STOPPED && !in->start) in->used = 0;
}

/* Control, with the lock held */
static void control(void) {
    pthread_mutex_lock(&pages_lock);
    clock_++;
    pthread_mutex_unlock(&pages_lock);
    for (int i = 0; i < INSTANCES; i++) if (I[i].used && !I[i].parent) obey(&I[i]);
    if (dirty) shared_buses();
    for (int depth = 0; depth < 4; depth++)
        for (int i = 0; i < INSTANCES; i++)
            if (I[i].used && I[i].depth == depth && (I[i].state == PLAYING || I[i].state == STOPPING)) step_instance(&I[i]);
    sounding_n = 0;
    for (int i = 0; i < INSTANCES; i++) { /* after all steps: nested events may have begun in this very one */
        instance *in = &I[i];
        if (!in->used || (in->state != PLAYING && in->state != STOPPING)) continue;
        sounding[sounding_n++] = i;
        for (int k = 0; k < in->e->buses.n; k++) set_bus(in, in->bus + k, D.bus + in->e->buses.at + k, in->fx, in->e->effects.at);
    }
    for (int i = 0; i < VOICES; i++) {
        voice *v = &V[i];
        if (!v->used) continue;
        if (v->dying) { /* its event may be gone: keep to the same shared bus */
            float a = 1, b = 1;
            v->l = v->r = 0;
            v->to = v->target == -1 ? master : route(NULL, v->target >= 0 ? v->target : v->shared, &a, &b);
            continue;
        }
        instance *in = v->p->in;
        v->shared = in->shared;
        v->l = v->r = amp(v->p->db);
        v->to = v->l > 0 ? route(in, v->p->out, &v->l, &v->r) : NULL;
        if (v->to) v->target = routed;
        else v->l = v->r = 0;
        if (in->silent == 1) { v->l = v->r = 0; continue; }
        int quiet = v->l + v->r < 1e-4f;
        prepare(v->s, v->pos >> 32, quiet ? 16000 : 56000, v->loop, v->fresh ? 0 : 1);
    }
}

static void mix_step(int16_t *out) {
    memset(master, 0, sizeof master);
    int order[VOICES], n = 0, mixed = 0;
    for (int i = 0; i < VOICES; i++) if (V[i].used) order[n++] = i;
    qsort(order, n, sizeof *order, strongest);
    for (int i = 0; i < n; i++) {
        voice *v = &V[order[i]];
        if (!v->dying && (v->p->in->silent == 1 ? v->now_l + v->now_r == 0 : v->p->in->silent == 2 && v->fresh)) continue; /* paused, or waiting */

        if (v->fresh && !v->dying) {
            if (!v->fade && v->pos < 64ll << 32) { v->now_l = v->l; v->now_r = v->r; } /* a sound's own start stays sharp */
            v->scale = v->fade ? 0 : 1;
            v->fresh = 0;
        }
        float l = v->l, r = v->r;
        if (v->dying) {
            if (v->fade > 0) { float k = (v->fade - 1.f) / v->fade; l = v->now_l * k; r = v->now_r * k; v->fade--; }
        } else if (v->fade > 0) { v->scale += (1 - v->scale) / v->fade; v->fade--; l *= v->scale; r *= v->scale; }
        int audible = l + r + v->now_l + v->now_r > 1e-4f;
        if (audible && mixed < MIXED) { mix_voice(v, v->to, l, r); mixed++; }
        else { /* keep its place without decoding it */
            int skip = N - (v->wait < N ? v->wait : N);
            v->wait -= N - skip;
            v->pos += (int64_t)(v->pitch * 4294967296.0) * skip;
            v->now_l = v->now_r = 0;
            int64_t end = (int64_t)v->s->samples << 32;
            if (v->pos >= end) {
                if (v->loop) v->pos %= end;
                else { if (v->p) v->p->voice = -1; v->used = 0; }
            }
        }
        if (v->dying && l + r <= 1e-5f) v->used = 0;
    }
    if (mixed > (int)stat_.voices) stat_.voices = mixed;
    for (int depth = 3; depth >= 0; depth--)
        for (int i = 0; i < sounding_n; i++) {
            instance *in = &I[sounding[i]];
            if (in->depth != depth) continue;
            for (int k = 0; k < in->e->buses.n; k++) {
                int b = in->turn[k];
                run_bus(in, in->bus + b, D.bus + in->e->buses.at + b, in->fx, in->e->effects.at, -2 - b);
            }
        }
    for (int k = 0; k < globals; k++) { int b = Gturn[k]; run_bus(NULL, G + b, D.bus + b, GF, 0, b); }
    static float limit = 1;
    float peak = 0;
    for (int i = 0; i < N * 2; i++) peak = fmaxf(peak, fabsf(master[i]));
    if (peak > stat_.peak) stat_.peak = peak;
    float to = peak > 0.98f ? 0.98f / peak : 1, from = limit;
    limit = to < limit ? to : limit + (to - limit) * 0.04f;
    if (limit < from) from = limit; /* loud parts must not pass before the gain is down */
    for (int i = 0; i < N * 2; i++) {
        float v = master[i] * (from + (limit - from) * i / (N * 2)) * 32767;
        out[i] = v > 32767 ? 32767 : v < -32767 ? -32767 : (int16_t)v;
    }
}

/* ---- Start, helper process and sound thread ---- */
extern char **environ;
static int pipe_fd = -1;
static pid_t player;
static pthread_t threads[2];

static void start_player(void) {
    const char *path = getenv("MIYOO_PLAYER");
    int p[2];
    if (!path) path = "../runtime/bin/player";
    if (access(path, X_OK) || pipe2(p, O_CLOEXEC)) { printf("AUDIO no player at %s\n", path); return; }
    fcntl(p[1], F_SETPIPE_SZ, 4096); /* 32 or 43 ms: more would make sounds late */
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[0], 0);
    char preload[256] = "", libs[] = "LD_LIBRARY_PATH=/mnt/SDCARD/miyoo/lib:/mnt/SDCARD/.tmp_update/lib:/config/lib:/customer/lib:/lib";
    const char *pad = getenv("MIYOO_PADSP");
    if (!pad) pad = "/mnt/SDCARD/miyoo/lib/libpadsp.so";
    if (!access(pad, R_OK)) snprintf(preload, sizeof preload, "LD_PRELOAD=%s", pad);
    else printf("AUDIO %s not found\n", pad);
    char device[256] = "";
    if (getenv("MIYOO_DSP")) snprintf(device, sizeof device, "MIYOO_DSP=%s", getenv("MIYOO_DSP")); /* tests */
    char *env[] = {libs, preload[0] ? preload : device, preload[0] ? device : NULL, NULL}, number[16], *argv[] = {(char *)path, number, NULL};
    snprintf(number, sizeof number, "%d", sample_rate);
    int e = posix_spawn(&player, path, &fa, NULL, argv, env);
    posix_spawn_file_actions_destroy(&fa);
    close(p[0]);
    if (e) { printf("AUDIO cannot start the player: %s\n", strerror(e)); close(p[1]); player = 0; return; }
    pipe_fd = p[1];
}

static void end_player(const char *why) {
    if (pipe_fd >= 0) close(pipe_fd);
    pipe_fd = -1;
    if (player > 0) {
        int s = 0, gone = 0;
        for (int i = 0; i < 20 && !(gone = waitpid(player, &s, WNOHANG) > 0); i++) usleep(10000);
        if (!gone) { kill(player, SIGKILL); usleep(10000); waitpid(player, &s, WNOHANG); }
        else if (why) printf("AUDIO player ended: %s %d\n", WIFSIGNALED(s) ? "signal" : "exit code", WIFSIGNALED(s) ? WTERMSIG(s) : WEXITSTATUS(s));
    }
    player = 0;
    if (why) printf("AUDIO stopped: %s\n", why);
    fflush(stdout);
}

/* When memory is short, the device or the player can stop for seconds. Wait for it, and start the player anew if needed. */
static void send_out(const int16_t *s, double *next) {
    static double stuck, again;
    static int tries;
    const char *p = (const char *)s;
    size_t left = N * 4;
    if (pipe_fd < 0 && again && now() > again) {
        again = 0;
        start_player();
        if (pipe_fd >= 0) printf("AUDIO player started again\n");
        fflush(stdout);
    }
    while (left && pipe_fd >= 0) {
        ssize_t n = write(pipe_fd, p, left);
        if (n > 0) { p += n; left -= n; stuck = 0; continue; }
        const char *why = NULL;
        if (n < 0 && errno != EAGAIN && errno != EINTR) why = "the player stopped";
        else {
            struct pollfd f = {pipe_fd, POLLOUT, 0};
            if (poll(&f, 1, 500) != 0) continue;
            if (!stuck) stuck = now();
            else if (now() - stuck > 10) why = "the sound device does not answer";
        }
        if (why) {
            int more = ++tries <= 10;
            end_player(why);
            printf(more ? "AUDIO trying again soon\n" : "AUDIO off for good\n");
            fflush(stdout);
            stuck = 0;
            again = more ? now() + 2 : 0;
        } else if (!running) return;
    }
    if (pipe_fd < 0) { /* keep time, so that events still begin and end */
        double t = now();
        *next += (double)N / sample_rate;
        if (*next < t - 0.5) *next = t;
        if (*next > t) usleep((useconds_t)((*next - t) * 1e6));
    }
}

static void *sound_thread(void *a) {
    (void)a;
#ifdef __arm__
    uint32_t fp;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fp));
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fp | 1 << 24)); /* tiny numbers count as zero */
#endif
    sigset_t all;
    sigemptyset(&all);
    sigaddset(&all, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    struct sched_param sp = {.sched_priority = 10};
    int rt = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    printf("AUDIO on: %d events, %d sounds, real-time %s\n", events, count[0], rt ? "no" : "yes");
    fflush(stdout);
    int16_t out[N * 2];
    double next = now(), report = next + 15, longest = 0;
    while (running) {
        double t = now();
        pthread_mutex_lock(&lock);
        control();
        pthread_mutex_unlock(&lock);
        mix_step(out);
        double w = now();
        stat_.work += w - t;
        if (w - t > longest) longest = w - t;
        stat_.steps++;
        send_out(out, &next);
        if (w > report) {
            pthread_mutex_lock(&pages_lock);
            printf("AUDIO load %.1f%%, longest step %.1f ms, voices %u, loudest %.3f, late blocks %u, waits %u; card: %u reads, %.0f ms longest, %.0f ms average\n",
                   100 * stat_.work / (stat_.steps * (double)N / sample_rate), longest * 1000, stat_.voices, stat_.peak, stat_.late, stat_.waits, card.reads,
                   card.longest * 1000, card.reads ? card.total * 1000 / card.reads : 0);
            memset(&card, 0, sizeof card);
            pthread_mutex_unlock(&pages_lock);
            fflush(stdout);
            memset(&stat_, 0, sizeof stat_);
            longest = 0;
            report = w + 30;
        }
    }
    return NULL;
}

static int load(const char *folder) {
    char path[512];
    struct stat st;
    snprintf(path, sizeof path, "%s/events.bin", folder);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) || st.st_size < 12 + 8 * TABLES) { if (fd >= 0) close(fd); return 0; }
    char *d = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (d == MAP_FAILED) { close(fd); return 0; }
    ssize_t got = 0, n;
    while (got < st.st_size && (n = read(fd, d + got, st.st_size - got)) > 0) got += n;
    close(fd);
    const uint32_t *h = (const uint32_t *)(void *)d;
    if (got != st.st_size || memcmp(d, "CMA3", 4) || h[1] != TABLES - 1 || (h[2] != 32000 && h[2] != 24000)) { munmap(d, st.st_size); return 0; }
    sample_rate = h[2];
    step_time = N * 48000.0 / sample_rate;
    const void **t = (const void **)&D;
    for (int i = 0; i < TABLES; i++) {
        t[i] = d + h[3 + i * 2];
        count[i] = h[4 + i * 2];
        if (h[3 + i * 2] + (uint64_t)count[i] * sizes[i] > (uint64_t)st.st_size) { munmap(d, st.st_size); return 0; }
    }
    snprintf(path, sizeof path, "%s/sounds.bin", folder);
    sounds_fd = open(path, O_RDONLY | O_CLOEXEC);
    if (sounds_fd < 0 || fstat(sounds_fd, &st)) return 0;
    posix_fadvise(sounds_fd, 0, 0, POSIX_FADV_RANDOM);
    page_count = (st.st_size + PAGE - 1) / PAGE;
    pool = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    slot_of = calloc(page_count, sizeof *slot_of);
    if (pool == MAP_FAILED || !slot_of) return 0;
    mlock(pool, PAGES * PAGE); /* sound that has to come back from the card is late */
    mlock(d, got);
    events = count[T_EVENT];
    vcas = count[T_VCA] > 32 ? 32 : count[T_VCA];
    globals = count[T_BUS]; global_effects = count[T_EFFECT];
    for (int i = 0; i < events; i++) {
        if (D.event[i].buses.at < globals) globals = D.event[i].buses.at;
        if (D.event[i].effects.at < global_effects) global_effects = D.event[i].effects.at;
    }
    G = calloc(globals + 1, sizeof *G);
    GF = calloc(global_effects + 1, sizeof *GF);
    Gturn = calloc(globals + 1, 1);
    vca_volume = calloc(vcas + 1, sizeof *vca_volume);
    last_entry = calloc(count[T_INSTRUMENT] + 1, 1);
    driven = calloc(count[T_EFFECT] + 1, 1);
    if (!G || !GF || !Gturn || !vca_volume || !last_entry || !driven || globals > 255) return 0;
    order_buses(Gturn, D.bus, globals);
    for (int i = 0; i < globals; i++) G[i].volume = 1;
    for (int i = 0; i < vcas; i++) vca_volume[i] = 1;
    for (int i = 0; i < count[T_EFFECT]; i++)
        if (D.effect[i].kind == E_SIDECHAIN) for (int k = 0; k < D.effect[i].side.n; k++) driven[(int)D.number[D.effect[i].side.at + k]] = 1;
    make_tables();
    return 1;
}

static void init(void) {
    static int done;
    if (done) return;
    done = 1;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&lock, &a);
    const char *folder = getenv("MIYOO_AUDIO");
    if (folder && !strcmp(folder, "0")) return;
    if (!load(folder ? folder : "audio")) { printf("AUDIO no usable sound files\n"); return; }
    silent = 0;
}

static void start_threads(void) {
    if (silent || running) return;
    running = 1;
    start_player();
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256 * 1024);
    pthread_create(&threads[1], &a, reader, NULL);
    pthread_create(&threads[0], &a, sound_thread, NULL);
    pthread_attr_destroy(&a);
}

/* ---- The calls the game makes ---- */
#define LOCK pthread_mutex_lock(&lock)
#define UNLOCK pthread_mutex_unlock(&lock)
static char system_, no_event;

static instance *get(void *h) { /* handles hold a position and a serial number, so old ones are noticed */
    uintptr_t v = (uintptr_t)h;
    unsigned i = v & 1023;
    return i >= 1 && i <= INSTANCES && I[i - 1].used && (uintptr_t)I[i - 1].generation == v >> 10 ? &I[i - 1] : NULL;
}
static int row_of(void *h) {
    uintptr_t a = (uintptr_t)h, b = (uintptr_t)D.event;
    return !silent && a >= b && a < b + events * sizeof(event_t) ? (int)((a - b) / sizeof(event_t)) : -1;
}
static int bus_of(void *h) { return !silent && (bus_t *)h >= D.bus && (bus_t *)h < D.bus + globals ? (int)((bus_t *)h - D.bus) : -1; }
static int vca_of(void *h) { return !silent && (vca_t *)h >= D.vca && (vca_t *)h < D.vca + vcas ? (int)((vca_t *)h - D.vca) : -1; }

API int32_t FMOD_Studio_System_Create(void **out, uint32_t version) { (void)version; init(); *out = &system_; return OK; }
API int32_t FMOD_Studio_System_Initialize(void *s, int32_t n, int32_t f, int32_t g, void *x) { (void)s; (void)n; (void)f; (void)g; (void)x; start_threads(); return OK; }
API int32_t FMOD_Studio_System_Update(void *s) {
    (void)s;
    if (silent) return OK;
    LOCK;
    for (int i = 0; i < INSTANCES; i++) if (I[i].used && I[i].start) I[i].ready = 1;
    UNLOCK;
    return OK;
}
API int32_t FMOD_Studio_System_Release(void *s) {
    (void)s;
    if (!running) return OK;
    pthread_mutex_lock(&pages_lock);
    running = 0;
    pthread_cond_broadcast(&pages_wake);
    pthread_mutex_unlock(&pages_lock);
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    end_player(NULL);
    return OK;
}
API int32_t FMOD_Studio_System_GetEvent(void *s, const char *path, void **out) {
    (void)s;
    *out = NULL;
    if (silent) { *out = &no_event; return OK; }
    for (int i = 0; i < events; i++) if (!strcmp(D.text + D.event[i].name, path)) { *out = (void *)(D.event + i); return OK; }
    return NOT_FOUND;
}
API int32_t FMOD_Studio_System_GetBus(void *s, const char *path, void **out) {
    (void)s;
    *out = NULL;
    if (silent) { *out = &no_event; return OK; }
    for (int i = 0; i < globals; i++) if (!strcmp(D.text + D.bus[i].name, path)) { *out = (void *)(D.bus + i); return OK; }
    return NOT_FOUND;
}
API int32_t FMOD_Studio_System_GetVCA(void *s, const char *path, void **out) {
    (void)s;
    *out = NULL;
    if (silent) { *out = &no_event; return OK; }
    for (int i = 0; i < vcas; i++) if (!strcmp(D.text + D.vca[i].name, path)) { *out = (void *)(D.vca + i); return OK; }
    return NOT_FOUND;
}
API int32_t FMOD_Studio_System_SetListenerAttributes(void *s, int32_t i, const float *a) {
    (void)s; (void)i;
    if (a) { LOCK; memcpy(listener, a, sizeof listener); UNLOCK; }
    return OK;
}
API int32_t FMOD_Studio_EventDescription_IsValid(void *e) { return e != NULL; }
API int32_t FMOD_Studio_EventDescription_GetPath(void *e, char *out, int32_t size, int32_t *need) {
    int row = row_of(e);
    const char *t = row < 0 ? "" : D.text + D.event[row].name;
    int n = strlen(t) + 1;
    if (need) *need = n;
    if (out && size > 0) { snprintf(out, size, "%s", t); if (size < n) return TRUNCATED; }
    return OK;
}
API int32_t FMOD_Studio_EventDescription_Is3D(void *e, int32_t *out) { int r = row_of(e); *out = r >= 0 && D.event[r].flags & 1; return OK; }
API int32_t FMOD_Studio_EventDescription_IsOneshot(void *e, int32_t *out) { int r = row_of(e); *out = r >= 0 && D.event[r].flags & 2 ? 1 : 0; return OK; }
API int32_t FMOD_Studio_EventDescription_IsSnapshot(void *e, int32_t *out) { int r = row_of(e); *out = r >= 0 && D.event[r].flags & 4 ? 1 : 0; return OK; }
API int32_t FMOD_Studio_EventDescription_GetLength(void *e, int32_t *out) { int r = row_of(e); *out = r >= 0 ? D.event[r].end / 48 : 0; return OK; }

static void want_sounds(int row, int *left) { /* the first page of what an instrument can play */
    const instrument_t *d = D.instrument + row;
    if (*left <= 0) return;
    if (d->kind == 0) { (*left)--; prepare(D.sound + d->what, d->trim, BLOCK, 0, 50); }
    else if (d->kind < 3) for (int i = 0; i < d->entries.n; i++) want_sounds(D.entry[d->entries.at + i].row, left);
}
API int32_t FMOD_Studio_EventDescription_LoadSampleData(void *e) {
    int row = row_of(e), left = 12;
    if (row < 0 || !running) return OK;
    const event_t *d = D.event + row;
    LOCK;
    for (int i = 0; i < d->locked.n && i < 8; i++) if (D.box[d->locked.at + i].start < 4800) want_sounds(D.box[d->locked.at + i].row, &left);
    for (int i = 0; i < d->boxes.n && i < 8; i++) if (D.box[d->boxes.at + i].start < 4800) want_sounds(D.box[d->boxes.at + i].row, &left);
    UNLOCK;
    return OK;
}
API int32_t FMOD_Studio_EventDescription_GetInstanceCount(void *e, int32_t *out) {
    int row = row_of(e), n = 0;
    if (row >= 0) { LOCK; for (int i = 0; i < INSTANCES; i++) n += I[i].used && I[i].row == row && !I[i].parent; UNLOCK; }
    *out = n;
    return OK;
}
API int32_t FMOD_Studio_EventDescription_ReleaseAllInstances(void *e) {
    int row = row_of(e);
    if (row < 0) return OK;
    LOCK;
    for (int i = 0; i < INSTANCES; i++) if (I[i].used && I[i].row == row && !I[i].parent) { I[i].command = 2; I[i].start = 0; I[i].released = 1; }
    UNLOCK;
    return OK;
}
API int32_t FMOD_Studio_EventDescription_CreateInstance(void *e, void **out) {
    static int told;
    int row = row_of(e);
    if (silent || row < 0) { *out = &no_event; return OK; }
    LOCK;
    instance *in = create(row, NULL, 0, NULL);
    for (int i = 0; i < INSTANCES && !in; i++) /* full: reuse a finished one that the game forgot */
        if (I[i].state == STOPPED && !I[i].parent && !I[i].start) { I[i].used = 0; in = create(row, NULL, 0, NULL); }
    if (!in && !told++) printf("AUDIO too many events at once\n");
    UNLOCK;
    *out = in ? (void *)((uintptr_t)in->generation << 10 | (uintptr_t)(in - I + 1)) : (void *)(uintptr_t)1023;
    return OK;
}

#define EVENT instance *in; if (silent) return OK; LOCK; if (!(in = get(h))) { UNLOCK; return INVALID_HANDLE; }
#define DONE UNLOCK; return OK;
API int32_t FMOD_Studio_EventInstance_IsValid(void *h) { if (silent) return 1; LOCK; int r = get(h) != NULL; UNLOCK; return r; }
API int32_t FMOD_Studio_EventInstance_GetDescription(void *h, void **out) { *out = &no_event; EVENT *out = (void *)in->e; DONE }
API int32_t FMOD_Studio_EventInstance_GetVolume(void *h, float *a, float *b) { if (a) *a = 1; if (b) *b = 1; EVENT if (a) *a = in->volume; if (b) *b = in->volume; DONE }
API int32_t FMOD_Studio_EventInstance_SetVolume(void *h, float v) { EVENT in->volume = clampf(v, 0, 4); DONE }
API int32_t FMOD_Studio_EventInstance_GetPitch(void *h, float *a, float *b) { if (a) *a = 1; if (b) *b = 1; EVENT if (a) *a = in->pitch; if (b) *b = in->pitch; DONE }
API int32_t FMOD_Studio_EventInstance_SetPitch(void *h, float v) { EVENT in->pitch = clampf(v, 0, 8); DONE }
API int32_t FMOD_Studio_EventInstance_Set3DAttributes(void *h, const float *a) { EVENT in->x = a[0]; in->y = a[1]; in->z = a[2]; DONE }
API int32_t FMOD_Studio_EventInstance_Get3DAttributes(void *h, float *a) { memset(a, 0, 12 * sizeof *a); a[8] = a[10] = 1; EVENT a[0] = in->x; a[1] = in->y; a[2] = in->z; DONE }
API int32_t FMOD_Studio_EventInstance_GetPaused(void *h, int32_t *out) { *out = 0; EVENT *out = in->paused; DONE }
API int32_t FMOD_Studio_EventInstance_SetPaused(void *h, int32_t v) { EVENT in->paused = v != 0; DONE }
API int32_t FMOD_Studio_EventInstance_Start(void *h) { EVENT if (in->state != STOPPED) in->command = 2; in->start = 1; in->ready = 0; DONE }
API int32_t FMOD_Studio_EventInstance_Stop(void *h, int32_t now_) { EVENT in->start = 0; if (in->state != STOPPED && in->command < 2) in->command = now_ == 1 ? 2 : 1; DONE }
API int32_t FMOD_Studio_EventInstance_Release(void *h) { EVENT in->released = 1; DONE } /* the next step lets go of it if it is over */
API int32_t FMOD_Studio_EventInstance_GetTimelinePosition(void *h, int32_t *out) { *out = 0; EVENT *out = in->pos > 0 ? (int32_t)(in->pos / 48) : 0; DONE }
API int32_t FMOD_Studio_EventInstance_SetTimelinePosition(void *h, int32_t ms) { EVENT in->from_ms = ms < 0 ? 0 : ms; DONE }
API int32_t FMOD_Studio_EventInstance_GetPlaybackState(void *h, int32_t *out) {
    *out = STOPPED;
    EVENT
    *out = in->start ? STARTING : in->command == 2 ? STOPPED : in->command == 1 ? STOPPING : in->state;
    DONE
}
API int32_t FMOD_Studio_EventInstance_TriggerCue(void *h) { EVENT in->cues++; DONE }
API int32_t FMOD_Studio_EventInstance_SetParameterValue(void *h, const char *name, float v) {
    EVENT
    for (int i = 0; i < in->e->params.n && i < 24; i++)
        if (!strcasecmp(D.text + D.param[in->e->params.at + i].name, name)) { in->want[i] = v; DONE }
    UNLOCK;
    return NOT_FOUND;
}
API int32_t FMOD_Studio_EventInstance_GetParameterValue(void *h, const char *name, float *a, float *b) {
    if (a) *a = 0;
    if (b) *b = 0;
    EVENT
    for (int i = 0; i < in->e->params.n && i < 24; i++)
        if (!strcasecmp(D.text + D.param[in->e->params.at + i].name, name)) { if (a) *a = in->want[i]; if (b) *b = in->now[i]; DONE }
    UNLOCK;
    return NOT_FOUND;
}

#define BUS int i = bus_of(h); if (i < 0) return silent ? OK : INVALID_HANDLE; LOCK;
API int32_t FMOD_Studio_Bus_GetVolume(void *h, float *a, float *b) { if (a) *a = 1; if (b) *b = 1; BUS if (a) *a = G[i].volume; if (b) *b = G[i].volume; DONE }
API int32_t FMOD_Studio_Bus_SetVolume(void *h, float v) { BUS G[i].volume = clampf(v, 0, 4); dirty = 1; DONE }
API int32_t FMOD_Studio_Bus_GetPaused(void *h, int32_t *out) { *out = 0; BUS *out = G[i].paused; DONE }
API int32_t FMOD_Studio_Bus_SetPaused(void *h, int32_t v) { BUS G[i].paused = v != 0; DONE }
API int32_t FMOD_Studio_Bus_GetMute(void *h, int32_t *out) { *out = 0; BUS *out = G[i].mute; DONE }
API int32_t FMOD_Studio_Bus_SetMute(void *h, int32_t v) { BUS G[i].mute = v != 0; dirty = 1; DONE }
API int32_t FMOD_Studio_Bus_StopAllEvents(void *h, int32_t now_) {
    BUS
    for (int k = 0; k < INSTANCES; k++) {
        int paused = 0, first = -1;
        float pitch = 0;
        if (!I[k].used || I[k].parent || (I[k].state == STOPPED && !I[k].start) || !passes(&I[k], i, &paused, &pitch, &first)) continue;
        I[k].start = 0;
        if (I[k].command < 2) I[k].command = now_ == 1 ? 2 : 1;
    }
    DONE
}
API int32_t FMOD_Studio_VCA_GetVolume(void *h, float *a, float *b) { int i = vca_of(h); if (a) *a = i < 0 ? 1 : vca_volume[i]; if (b) *b = i < 0 ? 1 : vca_volume[i]; return OK; }
API int32_t FMOD_Studio_VCA_SetVolume(void *h, float v) { int i = vca_of(h); if (i >= 0) { LOCK; vca_volume[i] = clampf(v, 0, 4); dirty = 1; UNLOCK; } return OK; }
