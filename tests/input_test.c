/* Checks that a button pressed and let go while the game stands still is not lost. A pipe stands in for the buttons.
 * Usage: input_test FOLDER */
#include "../runtime/sdl2_min.c"

static int buttons;
static int check(int ok, const char *what) { if (!ok) { printf("FAIL: %s\n", what); exit(1); } return ok; }
static void key(int code, int value) {
    struct input_event e = {.type = EV_KEY, .code = (uint16_t)code, .value = value};
    if (write(buttons, &e, sizeof e) != sizeof e) exit(2);
}
static void arrived(void) { /* wait until the input thread has seen everything: a last button shows that */
    static int on;
    key(KEY_T, on = !on);
    for (int i = 0; !__atomic_load_n(&later[10], __ATOMIC_ACQUIRE); i++) { check(i < 5000, "no input arrives"); usleep(1000); }
    check(SDL_GameControllerGetButton(NULL, 10) == on, "the last button");
}
static int jump(void) { return SDL_GameControllerGetButton(NULL, 0); }
static int is(int a, int b, int c) { int x = jump(), y = jump(), z = jump(); return x == a && y == b && z == c; }

int main(int argc, char **argv) {
    char path[512];
    if (argc != 2) return 2;
    snprintf(path, sizeof path, "%s/buttons", argv[1]);
    if (mkfifo(path, 0600) || (buttons = open(path, O_RDWR)) < 0) return 2;
    setenv("MIYOO_INPUT", path, 1);
    setenv("MIYOO_MOTOR", "/dev/null", 1);
    SDL_Init(0);
    check(is(0, 0, 0), "pressed at the start");
    key(KEY_LEFTCTRL, 1); arrived();
    check(is(1, 1, 1), "held");
    key(KEY_LEFTCTRL, 2); arrived();
    check(is(1, 1, 1), "still held");
    key(KEY_LEFTCTRL, 0); arrived();
    check(is(0, 0, 0), "let go");
    key(KEY_LEFTCTRL, 1); key(KEY_LEFTCTRL, 0); arrived();
    check(is(1, 0, 0), "a tap between two steps");
    key(KEY_LEFTCTRL, 1); arrived(); jump();
    key(KEY_LEFTCTRL, 0); key(KEY_LEFTCTRL, 1); arrived();
    check(is(0, 1, 1), "pressed again between two steps");
    for (int i = 0; i < 100; i++) key(KEY_LEFTCTRL, i & 1);
    arrived();
    for (int i = 0; i < LATER; i++) jump();
    check(is(1, 1, 1), "very many taps, then held");
    for (int i = 0; i < 101; i++) key(KEY_LEFTCTRL, i & 1);
    arrived();
    for (int i = 0; i < LATER; i++) jump();
    check(is(0, 0, 0), "very many taps, then let go");
    key(KEY_TAB, 1); key(KEY_TAB, 0); arrived();
    check(!SDL_GameControllerGetAxis(NULL, 5) && SDL_GameControllerGetAxis(NULL, 4) == 32767 && !SDL_GameControllerGetAxis(NULL, 4), "a tap on a trigger");
    for (int round = 0, on = 0; round < 300; round++) { /* taps and steps at the same time */
        for (int i = rand() % 12; i >= 0; i--) { key(KEY_LEFTCTRL, on = !on); if (rand() & 1) jump(); }
        arrived();
        for (int i = 0; i < LATER; i++) jump();
        check(is(on, on, on), "the game and the button disagree");
    }
    puts("no tap is lost");
    return 0;
}
