/* The part of the SDL2 interface that FNA uses, for the Miyoo Mini: one fixed window and one game controller.
 * Drawing is done by libFNA3D. Buttons map by position to an Xbox pad: Miyoo B is A, A is B, Y is X, X is Y.
 * MENU asks the game to quit; holding it for two seconds ends the process. */
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define API __attribute__((visibility("default")))
enum { WIN_W = 640, WIN_H = 360, QUIT = 0x100, WINDOWEVENT = 0x200, PAD_ADDED = 0x653, FOCUS_GAINED = 12, QUEUE = 16 };

typedef struct { uint32_t type, time; int32_t a; uint8_t event, pad[3]; int32_t d1, d2; uint8_t rest[32]; } event; /* 56 bytes */
_Static_assert(sizeof(event) == 56, "SDL_Event size");
typedef struct { uint32_t format; int32_t w, h, hz; void *data; } display_mode;
typedef struct { int32_t type, a, b; } bind;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static event queue[QUEUE];
static int queued;
/* The game asks for the state of every button once per step. A button that is pressed and let go again while the game stands
 * still would never be seen, so each step is told at most one change per button, and the next one the next change. Of many
 * taps during a long stop only one is kept: the others were not meant for what happens now. */
enum { L2 = 15, R2, INPUTS, LATER = 2 };
static uint8_t told[INPUTS], down[INPUTS]; /* what the game knows; what is true */
static int32_t later[INPUTS];              /* changes it has not been told yet */
static void press(int b, int on) {         /* only the input thread */
    int32_t n = __atomic_load_n(&later[b], __ATOMIC_RELAXED);
    if (down[b] == on) return;
    down[b] = on;
    while (!__atomic_compare_exchange_n(&later[b], &n, n < LATER ? n + 1 : n - 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {} /* too many: leave out two */
}
static int state(int b) {                  /* only the game thread */
    if (__atomic_load_n(&later[b], __ATOMIC_RELAXED) > 0) {
        __atomic_fetch_sub(&later[b], 1, __ATOMIC_RELAXED);
        told[b] ^= 1;
    }
    return told[b];
}
static int started;
static char handle[64];

static void push(uint32_t type, int32_t a, uint8_t ev) {
    pthread_mutex_lock(&lock);
    if (queued < QUEUE) queue[queued++] = (event){.type = type, .a = a, .event = ev};
    pthread_mutex_unlock(&lock);
}
static int take(event *out, uint32_t lo, uint32_t hi, int remove) {
    int found = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < queued && !found; i++)
        if (queue[i].type >= lo && queue[i].type <= hi) {
            if (out) *out = queue[i];
            if (remove) memmove(queue + i, queue + i + 1, (--queued - i) * sizeof *queue);
            found = 1;
        }
    pthread_mutex_unlock(&lock);
    return found;
}

/* The vibration motor is on or off, on a pin where 0 means on. Weaker vibration is made of short pulses. */
static struct { pthread_mutex_t m; pthread_cond_t c; int fd, strength; double until; } motor = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, -1, 0, 0};
static double seconds(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void motor_set(int on) { if (motor.fd >= 0 && pwrite(motor.fd, on ? "0" : "1", 1, 0) != 1) {} }
static void motor_stop(void) { motor_set(0); }
static void *motor_loop(void *arg) {
    enum { PULSE_US = 20000 };
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&motor.m);
        while (!motor.strength) pthread_cond_wait(&motor.c, &motor.m);
        if (motor.until && seconds() >= motor.until) motor.strength = 0;
        int s = motor.strength;
        pthread_mutex_unlock(&motor.m);
        int on = s ? PULSE_US / 100 * (30 + s * 7 / 10) : 0; /* below about a third it does not turn */
        if (on) { motor_set(1); usleep(on); }
        if (on < PULSE_US - 1000) { motor_set(0); if (s) usleep(PULSE_US - on); }
        pthread_mutex_lock(&motor.m);
        if (!motor.strength) motor_set(0);
        pthread_mutex_unlock(&motor.m);
    }
    return NULL;
}
static void pin(const char *file, const char *text) {
    int fd = open(file, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, text, strlen(text)) < 0) {} /* already exported */
    close(fd);
}
static void motor_start(void) {
    const char *path = getenv("MIYOO_MOTOR"); /* for the tests */
    if (!path) {
        pin("/sys/class/gpio/export", "48");
        pin("/sys/class/gpio/gpio48/direction", "out");
        path = "/sys/class/gpio/gpio48/value";
    }
    pthread_t t;
    motor.fd = open(path, O_WRONLY | O_CLOEXEC);
    if (motor.fd < 0) { fputs("SDL: no vibration motor\n", stderr); return; }
    motor_set(0);
    atexit(motor_stop);
    if (!pthread_create(&t, NULL, motor_loop, NULL)) pthread_detach(t);
}

static void *force_quit(void *arg) {
    volatile int *held = arg;
    for (int i = 0; i < 20; i++) {
        usleep(100000);
        if (!*held) return NULL;
    }
    fputs("SDL: MENU held, stopping\n", stderr);
    motor_stop();
    _exit(3);
}

static void *read_input(void *arg) {
    static const struct { uint16_t key; int8_t button; } map[] = {
        {KEY_LEFTCTRL, 0}, {KEY_SPACE, 1}, {KEY_LEFTALT, 2}, {KEY_LEFTSHIFT, 3}, {KEY_RIGHTCTRL, 4}, {KEY_ENTER, 6},
        {KEY_E, 9}, {KEY_T, 10}, {KEY_UP, 11}, {KEY_DOWN, 12}, {KEY_LEFT, 13}, {KEY_RIGHT, 14}, {KEY_TAB, L2}, {KEY_BACKSPACE, R2}};
    static volatile int menu;
    struct input_event e;
    int fd = (int)(intptr_t)arg;
    while (read(fd, &e, sizeof e) == sizeof e) {
        if (e.type != EV_KEY || e.value == 2) continue;
        for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (map[i].key == e.code) press(map[i].button, e.value != 0);
        if (e.code == KEY_ESC) {
            pthread_t t;
            if (e.value && !menu && !pthread_create(&t, NULL, force_quit, (void *)&menu)) { pthread_detach(t); push(QUIT, 0, 0); }
            menu = e.value;
        }
    }
    return NULL;
}

static int start(void) {
    if (started) return 0;
    started = 1;
    const char *path = getenv("MIYOO_INPUT");
    int fd = open(path ? path : "/dev/input/event0", O_RDONLY | O_CLOEXEC);
    pthread_t t;
    if (fd < 0) fputs("SDL: no input device\n", stderr);
    else if (!pthread_create(&t, NULL, read_input, (void *)(intptr_t)fd)) pthread_detach(t);
    motor_start();
    push(PAD_ADDED, 0, 0);
    return 0;
}

/* start, hints, paths */
API int SDL_Init(uint32_t f) { (void)f; return start(); }
API int SDL_InitSubSystem(uint32_t f) { (void)f; return start(); }
API void SDL_Quit(void) {}
API void SDL_SetMainReady(void) {}
API const char *SDL_GetPlatform(void) { return "Linux"; }
API const char *SDL_GetError(void) { return ""; }
API void SDL_ClearError(void) {}
API void SDL_free(void *p) { free(p); }
API const char *SDL_GetHint(const char *n) { return getenv(n); }
API int SDL_SetHint(const char *n, const char *v) { (void)n; (void)v; return 1; }
API int SDL_SetHintWithPriority(const char *n, const char *v, int p) { (void)n; (void)v; (void)p; return 1; }
API int SDL_GetHintBoolean(const char *n, int d) { const char *v = getenv(n); return v && *v ? *v != '0' : d; }
API char *SDL_GetBasePath(void) {
    char b[1024];
    if (!getcwd(b, sizeof b - 1)) return NULL;
    strcat(b, "/");
    return strdup(b);
}
API char *SDL_GetPrefPath(const char *org, const char *app) {
    const char *home = getenv("HOME");
    char b[1024];
    (void)org;
    snprintf(b, sizeof b, "%s/%s/", home ? home : ".", app ? app : "app");
    mkdir(b, 0777);
    return strdup(b);
}
API void *SDL_RWFromFile(const char *f, const char *m) { (void)f; (void)m; return NULL; }
API void *SDL_LoadFile(const char *f, size_t *n) { (void)f; if (n) *n = 0; return NULL; }
API void *SDL_LoadBMP_RW(void *r, int f) { (void)r; (void)f; return NULL; }
API int SDL_ShowSimpleMessageBox(uint32_t f, const char *t, const char *m, void *w) {
    (void)f; (void)w;
    fprintf(stderr, "%s: %s\n", t ? t : "", m ? m : "");
    return 0;
}

/* events */
API void SDL_PumpEvents(void) {}
API int SDL_PollEvent(event *e) { return take(e, 0, 0xffffffffu, e != NULL); }
API int SDL_PeepEvents(event *e, int n, int action, uint32_t lo, uint32_t hi) {
    int k = 0;
    if (action == 0) return 0; /* adding events is not needed */
    if (action == 1) return take(e, lo, hi, 0);
    while (k < n && take(e + k, lo, hi, 1)) k++;
    return k;
}
API int SDL_GetEventFilter(void **f, void **u) { *f = *u = NULL; return 0; }
API void SDL_SetEventFilter(void *f, void *u) { (void)f; (void)u; }

/* window and display */
API void *SDL_CreateWindow(const char *t, int x, int y, int w, int h, uint32_t f) {
    (void)t; (void)x; (void)y; (void)w; (void)h; (void)f;
    push(WINDOWEVENT, 1, FOCUS_GAINED);
    return handle;
}
API void SDL_DestroyWindow(void *w) { (void)w; }
API void SDL_ShowWindow(void *w) { (void)w; }
API void SDL_RestoreWindow(void *w) { (void)w; }
API void SDL_SetWindowTitle(void *w, const char *t) { (void)w; (void)t; }
API void SDL_SetWindowIcon(void *w, void *s) { (void)w; (void)s; }
API void SDL_SetWindowBordered(void *w, int b) { (void)w; (void)b; }
API void SDL_SetWindowResizable(void *w, int b) { (void)w; (void)b; }
API void SDL_SetWindowPosition(void *w, int x, int y) { (void)w; (void)x; (void)y; }
API void SDL_SetWindowSize(void *w, int x, int y) { (void)w; (void)x; (void)y; }
API int SDL_SetWindowFullscreen(void *w, uint32_t f) { (void)w; (void)f; return 0; }
API void SDL_GetWindowPosition(void *w, int *x, int *y) { (void)w; if (x) *x = 0; if (y) *y = 0; }
API void SDL_GetWindowSize(void *w, int *x, int *y) { (void)w; if (x) *x = WIN_W; if (y) *y = WIN_H; }
API uint32_t SDL_GetWindowFlags(void *w) { (void)w; return 4 | 0x200 | 0x400; } /* shown, focused */
API uint32_t SDL_GetWindowID(void *w) { (void)w; return 1; }
API int SDL_GetWindowDisplayIndex(void *w) { (void)w; return 0; }
API int SDL_GetNumVideoDisplays(void) { return 1; }
API int SDL_GetNumDisplayModes(int d) { (void)d; return 1; }
API int SDL_GetDisplayMode(int d, int i, display_mode *m) { (void)d; (void)i; *m = (display_mode){0x16362004, WIN_W, WIN_H, 60, NULL}; return 0; }
API int SDL_GetCurrentDisplayMode(int d, display_mode *m) { return SDL_GetDisplayMode(d, 0, m); }
API const char *SDL_GetDisplayName(int d) { (void)d; return "Miyoo"; }
API void SDL_DisableScreenSaver(void) {}
API void SDL_EnableScreenSaver(void) {}
API void *SDL_CreateRGBSurfaceFrom(void *p, int w, int h, int d, int s, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    (void)p; (void)w; (void)h; (void)d; (void)s; (void)r; (void)g; (void)b; (void)a;
    return NULL;
}
API void SDL_FreeSurface(void *s) { (void)s; }

/* keyboard, mouse and touch: none */
API int SDL_GetKeyFromScancode(int s) { (void)s; return 0; }
API void SDL_StartTextInput(void) {}
API void SDL_StopTextInput(void) {}
API void SDL_SetTextInputRect(void *r) { (void)r; }
API int SDL_ShowCursor(int t) { (void)t; return 0; }
API int SDL_GetRelativeMouseMode(void) { return 0; }
API int SDL_SetRelativeMouseMode(int e) { (void)e; return 0; }
static uint32_t mouse(int *x, int *y) { if (x) *x = 0; if (y) *y = 0; return 0; }
API uint32_t SDL_GetMouseState(int *x, int *y) { return mouse(x, y); }
API uint32_t SDL_GetGlobalMouseState(int *x, int *y) { return mouse(x, y); }
API uint32_t SDL_GetRelativeMouseState(int *x, int *y) { return mouse(x, y); }
API void SDL_WarpMouseInWindow(void *w, int x, int y) { (void)w; (void)x; (void)y; }
API int SDL_GetNumTouchDevices(void) { return 0; }
API int64_t SDL_GetTouchDevice(int i) { (void)i; return 0; }
API int SDL_GetNumTouchFingers(int64_t t) { (void)t; return 0; }
API void *SDL_GetTouchFinger(int64_t t, int i) { (void)t; (void)i; return NULL; }

/* the controller */
API int SDL_GameControllerAddMappingsFromRW(void *r, int f) { (void)r; (void)f; return 0; }
API void *SDL_GameControllerOpen(int i) { return i == 0 ? handle : NULL; }
API void SDL_GameControllerClose(void *c) { (void)c; }
API const char *SDL_GameControllerName(void *c) { (void)c; return "Miyoo Mini"; }
API void *SDL_GameControllerGetJoystick(void *c) { return c; }
API int SDL_JoystickInstanceID(void *j) { (void)j; return 0; }
API int SDL_JoystickGetType(void *j) { (void)j; return 1; }
API uint16_t SDL_JoystickGetVendor(void *j) { (void)j; return 0x045e; }
API uint16_t SDL_JoystickGetProduct(void *j) { (void)j; return 0x028e; }
API uint8_t SDL_GameControllerGetButton(void *c, int b) { (void)c; return b >= 0 && b < L2 ? state(b) : 0; }
API int16_t SDL_GameControllerGetAxis(void *c, int a) { (void)c; return (a == 4 || a == 5) && state(a == 4 ? L2 : R2) ? 32767 : 0; }
API bind SDL_GameControllerGetBindForButton(void *c, int b) {
    (void)c;
    return (bind){(b >= 0 && b <= 4) || b == 6 || (b >= 9 && b <= 14), b, 0};
}
API bind SDL_GameControllerGetBindForAxis(void *c, int a) { (void)c; return (bind){a == 4 || a == 5 ? 2 : 0, a, 0}; }
API int SDL_GameControllerRumble(void *c, uint16_t l, uint16_t h, uint32_t ms) {
    (void)c;
    if (motor.fd < 0) return -1;
    int most = l > h ? l : h, s = most * 100 / 65535;
    pthread_mutex_lock(&motor.m);
    motor.strength = most && !s ? 1 : s;
    motor.until = ms ? seconds() + ms / 1e3 : 0;
    if (!s) motor_set(0);
    pthread_cond_signal(&motor.c);
    pthread_mutex_unlock(&motor.m);
    return 0;
}
API int SDL_GameControllerRumbleTriggers(void *c, uint16_t l, uint16_t r, uint32_t ms) { (void)c; (void)l; (void)r; (void)ms; return -1; }
API int SDL_GameControllerHasLED(void *c) { (void)c; return 0; }
API int SDL_GameControllerSetLED(void *c, uint8_t r, uint8_t g, uint8_t b) { (void)c; (void)r; (void)g; (void)b; return -1; }
API int SDL_GameControllerHasSensor(void *c, int s) { (void)c; (void)s; return 0; }
API int SDL_GameControllerIsSensorEnabled(void *c, int s) { (void)c; (void)s; return 0; }
API int SDL_GameControllerSetSensorEnabled(void *c, int s, int e) { (void)c; (void)s; (void)e; return -1; }
API int SDL_GameControllerGetSensorData(void *c, int s, float *d, int n) { (void)c; (void)s; (void)d; (void)n; return -1; }

/* audio: none */
API int SDL_GetNumAudioDevices(int c) { (void)c; return 0; }
API const char *SDL_GetAudioDeviceName(int i, int c) { (void)i; (void)c; return NULL; }
API uint32_t SDL_OpenAudioDevice(const char *d, int c, void *want, void *got, int a) { (void)d; (void)c; (void)want; (void)got; (void)a; return 0; }
API void SDL_PauseAudioDevice(uint32_t d, int p) { (void)d; (void)p; }
API uint32_t SDL_GetQueuedAudioSize(uint32_t d) { (void)d; return 0; }
API uint32_t SDL_DequeueAudio(uint32_t d, void *p, uint32_t n) { (void)d; (void)p; (void)n; return 0; }
