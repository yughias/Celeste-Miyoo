/* Plays events through runtime/audio.c without a sound device and checks or saves the result.
 *
 * Usage: audio_test AUDIO_DIR                     every event for a while: no crash, no lost voices, sane levels
 *        audio_test AUDIO_DIR out.wav SECONDS EVENT [@time name=value | @time stop]...    save one event *        audio_test AUDIO_DIR live SECONDS               with all threads and the player (MIYOO_PLAYER, MIYOO_DSP) */
#include "../runtime/audio.c"

static int16_t out[N * 2];
static float loudest;
static double energy, tick_work, tick_longest;

static void tick(void) {
    double t = now();
    FMOD_Studio_System_Update(NULL);
    control();
    mix_step(out);
    t = now() - t;
    tick_work += t;
    if (t > tick_longest) tick_longest = t;
    pthread_mutex_lock(&pages_lock);
    while (read_page()) {}
    pthread_mutex_unlock(&pages_lock);
    for (int i = 0; i < N * 2; i++) { float a = fabsf(out[i] / 32768.f); if (a > loudest) loudest = a; energy += a * a; }
}

static int left(void) {
    int n = 0;
    for (int i = 0; i < INSTANCES; i++) n += I[i].used;
    for (int i = 0; i < PLAYS; i++) n += P[i].live;
    for (int i = 0; i < VOICES; i++) n += V[i].used;
    for (int i = 0; i < BUFFERS; i++) n += mix_used[i];
    return n;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    setenv("MIYOO_AUDIO", argv[1], 1);
    void *sys, *d, *in;
    float at[12] = {0};
    FMOD_Studio_System_Create(&sys, 0);
    if (silent) { puts("cannot load"); return 1; }
    if (argc == 4 && !strcmp(argv[2], "live")) {
        static const char *names[] = {"event:/char/madeline/jump", "event:/char/madeline/landing", "event:/char/madeline/dash_red_left", "event:/char/madeline/death",
                                      "event:/game/general/strawberry_get", "event:/env/local/campfire_loop", "event:/char/dialogue/madeline"};
        void *music, *bus, *snap, *loops[4] = {0};
        FMOD_Studio_System_Initialize(sys, 64, 0, 0, NULL);
        FMOD_Studio_System_GetEvent(sys, "event:/music/lvl9/main", &d);
        FMOD_Studio_EventDescription_LoadSampleData(d);
        FMOD_Studio_EventDescription_CreateInstance(d, &music);
        FMOD_Studio_EventInstance_Start(music);
        FMOD_Studio_EventInstance_Release(music);
        if (FMOD_Studio_System_GetBus(sys, "bus:/gameplay_sfx", &bus)) return 1;
        if (FMOD_Studio_System_GetEvent(sys, "snapshot:/game_gen_dash_assist_active", &d)) return 1;
        FMOD_Studio_EventDescription_CreateInstance(d, &snap);
        double end = now() + atof(argv[3]), longest = 0;
        for (int i = 0; now() < end; i++) {
            double t = now();
            if (i % 5 == 0) {
                FMOD_Studio_System_GetEvent(sys, names[rand() % 7], &d);
                FMOD_Studio_EventDescription_LoadSampleData(d);
                FMOD_Studio_EventDescription_CreateInstance(d, &in);
                at[0] = rand() % 200 - 100;
                FMOD_Studio_EventInstance_Set3DAttributes(in, at);
                FMOD_Studio_EventInstance_Start(in);
                int k = rand() % 4;
                if (loops[k]) { FMOD_Studio_EventInstance_Stop(loops[k], rand() & 1); FMOD_Studio_EventInstance_Release(loops[k]); }
                loops[k] = in;
            }
            if (i % 200 == 50) FMOD_Studio_EventInstance_Start(snap);
            if (i % 200 == 120) FMOD_Studio_EventInstance_Stop(snap, 0);
            if (i % 150 == 140) FMOD_Studio_Bus_SetPaused(bus, 1);
            if (i % 150 == 149) FMOD_Studio_Bus_SetPaused(bus, 0);
            if (i % 330 == 329) FMOD_Studio_Bus_StopAllEvents(bus, 1);
            FMOD_Studio_System_Update(sys);
            t = now() - t;
            if (t > longest) longest = t;
            usleep(16000);
        }
        int32_t ms;
        int alive = FMOD_Studio_EventInstance_GetTimelinePosition(music, &ms) == OK;
        printf("live: music %s at %d ms, longest wait for the game %.2f ms, player %s\n", alive ? "plays" : "gone", ms, longest * 1000, pipe_fd >= 0 ? "runs" : "gone");
        int failed = !alive || pipe_fd < 0;
        FMOD_Studio_System_Release(sys);
        return failed;
    }
    running = 1;
    if (argc >= 5) {
        FILE *f = fopen(argv[2], "wb");
        int steps_ = atof(argv[3]) * sample_rate / N;
        uint32_t bytes = steps_ * N * 4, h[11] = {0x46464952, bytes + 36, 0x45564157, 0x20746d66, 16, 2 << 16 | 1, sample_rate, sample_rate * 4, 16 << 16 | 4, 0x61746164, bytes};
        if (!f || FMOD_Studio_System_GetEvent(sys, argv[4], &d)) { puts("no such event"); return 1; }
        fwrite(h, 1, 44, f);
        FMOD_Studio_EventDescription_CreateInstance(d, &in);
        FMOD_Studio_EventInstance_Set3DAttributes(in, at);
        for (int i = 5; i + 1 < argc && atof(argv[i] + 1) == 0; i += 2) {
            char *v = strchr(argv[i + 1], '=');
            if (v) { *v = 0; if (FMOD_Studio_EventInstance_SetParameterValue(in, argv[i + 1], atof(v + 1))) puts("no such parameter"); *v = '='; }
        }
        FMOD_Studio_EventInstance_Start(in);
        for (int s = 0; s < steps_; s++) {
            for (int i = 5; i + 1 < argc; i += 2) if ((int)(atof(argv[i] + 1) * sample_rate / N) == s && s) {
                char *v = strchr(argv[i + 1], '=');
                if (v) { *v = 0; FMOD_Studio_EventInstance_SetParameterValue(in, argv[i + 1], atof(v + 1)); *v = '='; }
                else FMOD_Studio_EventInstance_Stop(in, 0);
            }
            tick();
            fwrite(out, 1, sizeof out, f);
            if (s % (sample_rate / N) == 0) {
                int32_t st, ms, n = 0;
                FMOD_Studio_EventInstance_GetPlaybackState(in, &st);
                FMOD_Studio_EventInstance_GetTimelinePosition(in, &ms);
                for (int i = 0; i < VOICES; i++) n += V[i].used;
                printf("%3d s: state %d, timeline %d ms, %d voices, level %.3f, peak %.2f\n", s * N / sample_rate, st, ms, n, sqrt(energy / sample_rate / 2), loudest);
                energy = loudest = 0;
            }
        }
        fclose(f);
        printf("%.3f ms per step, longest %.3f; late %u, waits %u\n", tick_work * 1000 / steps_, tick_longest * 1000, stat_.late, stat_.waits);
        return 0;
    }
    int quiet = 0, loud = 0, endless = 0, bad = 0, early = 0;
    for (int e = 0; e < events; e++) {
        const char *name = D.text + D.event[e].name;
        FMOD_Studio_System_GetEvent(sys, name, &d);
        FMOD_Studio_EventDescription_CreateInstance(d, &in);
        FMOD_Studio_EventInstance_Set3DAttributes(in, at);
        FMOD_Studio_EventInstance_Start(in);
        loudest = 0; energy = 0;
        int32_t st = PLAYING, one;
        int s = 0, most = 0, astray = 0;
        FMOD_Studio_EventDescription_IsOneshot(d, &one);
        for (; s < 60 * sample_rate / N && st != STOPPED; s++) {
            if (s == 4 * sample_rate / N) for (int k = 0; k < D.event[e].params.n; k++) in ? FMOD_Studio_EventInstance_SetParameterValue(in, D.text + D.param[D.event[e].params.at + k].name, D.param[D.event[e].params.at + k].high) : 0;
            if (s == 20 * sample_rate / N && !one) FMOD_Studio_EventInstance_Stop(in, 0);
            tick();
            FMOD_Studio_EventInstance_GetPlaybackState(in, &st);
            int n = 0;
            for (int i = 0; i < VOICES; i++) {
                n += V[i].used;
                if (V[i].used && V[i].p && V[i].p->out == -1 && V[i].p->in->e->buses.n) astray = 1;
            }
            if (n > most) most = n;
        }
        if (astray) { printf("%s has sounds that skip its volume\n", name); bad++; }
        if (most > 16) { printf("%s piles up %d voices\n", name, most); bad++; }
        if (st != STOPPED) { printf("does not end: %s\n", name); endless++; FMOD_Studio_EventInstance_Stop(in, 1); }
        if (!one && !(D.event[e].flags & 4) && s < 7 * sample_rate / N) early++;
        FMOD_Studio_EventInstance_Release(in);
        for (int i = 0; i < 2000 && left(); i++) tick();
        if (left()) { printf("%s leaves %d things behind\n", name, left()); bad++; }
        if (!(D.event[e].flags & 4) && loudest < 0.002f) { printf("silent: %s\n", name); quiet++; }
        if (loudest > 0.97f) loud++;
        if (FMOD_Studio_EventInstance_Start(in) != INVALID_HANDLE) { printf("old handle still works: %s\n", name); bad++; }
    }
    /* A snapshot that depends on distance fades in while the listener comes closer; it must not switch. */
    if (!FMOD_Studio_System_GetEvent(sys, "event:/env/local/03_resort/pico8_machine", &d)) {
        int partial = 0;
        float last = -1;
        FMOD_Studio_EventDescription_CreateInstance(d, &in);
        at[0] = 260;
        FMOD_Studio_EventInstance_Set3DAttributes(in, at);
        FMOD_Studio_EventInstance_Start(in);
        for (; at[0] > 60; at[0] -= 10) {
            FMOD_Studio_EventInstance_Set3DAttributes(in, at);
            for (int i = 0; i < 4; i++) tick();
            for (int i = 0; i < INSTANCES; i++) if (I[i].used && I[i].e->snapshot >= 0) {
                partial += I[i].strength > 0.05f && I[i].strength < 0.95f;
                last = I[i].strength;
            }
        }
        if (partial < 5 || last < 0.99f) { printf("a snapshot does not fade with distance: %d steps between, %.2f at the end\n", partial, last); bad++; }
        FMOD_Studio_EventInstance_Stop(in, 1);
        FMOD_Studio_EventInstance_Release(in);
        tick();
    }
    /* Loops must still sound after minutes: some fade by the place on the timeline, others end exactly between two steps. */
    static const char *lasting[] = {"event:/music/lvl3/clean", "event:/music/lvl3/explore", "event:/music/lvl9/main", "event:/music/lvl7/main",
                                    "event:/new_content/music/lvl10/part01", "event:/classic/sfx62", "event:/game/09_core/conveyor_activate"};
    for (unsigned k = 0; k < sizeof lasting / sizeof *lasting; k++) {
        if (FMOD_Studio_System_GetEvent(sys, lasting[k], &d)) { printf("no event %s\n", lasting[k]); bad++; continue; }
        int state;
        FMOD_Studio_EventDescription_CreateInstance(d, &in);
        FMOD_Studio_EventInstance_Start(in);
        if (strstr(lasting[k], "part01")) FMOD_Studio_EventInstance_SetParameterValue(in, "progress", 1); /* silent at 0 */
        for (int i = 0; i < 260 * sample_rate / N; i++) {
            if (i == 200 * sample_rate / N) energy = 0;
            tick();
        }
        FMOD_Studio_EventInstance_GetPlaybackState(in, &state);
        double level = sqrt(energy / (60. * sample_rate * 2));
        if (state != PLAYING || level < 3e-4) { printf("%s is lost after some minutes: state %d, level %.5f\n", lasting[k], state, level); bad++; }
        FMOD_Studio_EventInstance_Stop(in, 1);
        FMOD_Studio_EventInstance_Release(in);
        tick();
    }
    /* Where a timeline goes back, what is locked to it goes on, also if a sound ends at that very moment: at each loop, from several places. */
    int loops_ = 0;
    for (int e = 0; e < events; e++) {
        const event_t *v = D.event + e;
        int lost = 0;
        for (int j = v->jumps.at; j < v->jumps.at + v->jumps.n && v->locked.n; j++) {
            if (!D.jump[j].loop || D.jump[j].conditions.n || D.jump[j].start < 96000 || D.jump[j].to >= D.jump[j].start) continue;
            for (int k = 0; k < 12; k++) {
                FMOD_Studio_EventDescription_CreateInstance((void *)(uintptr_t)v, &in);
                FMOD_Studio_EventInstance_SetTimelinePosition(in, D.jump[j].start / 48 - 200 - k * 7);
                FMOD_Studio_EventInstance_Start(in);
                for (int i = 0; i < sample_rate / N; i++) tick();
                instance *at_ = get(in);
                for (int i = v->locked.at; at_ && at_->state == PLAYING && i < v->locked.at + v->locked.n; i++) {
                    const instrument_t *q = D.instrument + D.box[i].row;
                    double from = at_->pos - D.box[i].start;
                    if (from < 9600 || from > D.box[i].len - 9600. || q->chance < 100 || q->kind) continue;
                    if (q->loops >= 0 && from * (sample_rate / 48000.) + q->trim > D.sound[q->what].samples - 4800) continue;
                    lost += !active_box(at_, i);
                }
                loops_++;
                FMOD_Studio_EventInstance_Stop(in, 1);
                FMOD_Studio_EventInstance_Release(in);
                tick();
            }
        }
        if (lost) { printf("%s loses %d sounds where it loops\n", D.text + v->name, lost); bad++; }
    }
    if (loops_ < 100) { printf("only %d loops tried\n", loops_); bad++; }
    /* Four parts hand over to each other between the sections of this music. While a section repeats, its one part goes on at full level. */
    FMOD_Studio_System_GetEvent(sys, "event:/music/lvl3/clean", &d);
    FMOD_Studio_EventDescription_CreateInstance(d, &in);
    FMOD_Studio_EventInstance_Start(in);
    for (int section = 1, before = -1; section <= 4; section++) {
        int part = -1, wrong = 0;
        FMOD_Studio_EventInstance_SetParameterValue(in, "progress", section);
        for (int i = 0; i < 60 * sample_rate / N; i++) {
            tick();
            if (i < 30 * sample_rate / N) continue;
            for (int k = 0; k < PLAYS; k++) {
                if (!P[k].live || P[k].locked) continue;
                if (P[k].db > -0.5f) { if (part < 0) part = P[k].row; wrong += P[k].row != part; }
                else wrong += P[k].db > -70 || P[k].row == part;
            }
        }
        if (wrong || part < 0 || part == before) { printf("section %d of lvl3/clean does not keep its own part: %d\n", section, wrong); bad++; }
        before = part;
    }
    FMOD_Studio_EventInstance_Stop(in, 1);
    FMOD_Studio_EventInstance_Release(in);
    tick();
    /* A line of dialogue goes through several jumps before its first sound, also inside another event: the voice must not come late or never. */
    static const char *speakers[] = {"event:/char/dialogue/madeline", "event:/char/dialogue/madeline_mirror", "event:/char/dialogue/theo_webcam", "event:/char/dialogue/oshiro"};
    for (int s = 0; s < 4; s++)
        for (int face = 1; face <= 8; face++) {
            int first = -1;
            FMOD_Studio_System_GetEvent(sys, speakers[s], &d);
            FMOD_Studio_EventDescription_CreateInstance(d, &in);
            FMOD_Studio_EventInstance_SetParameterValue(in, "dialogue_portrait", face);
            FMOD_Studio_EventInstance_Start(in);
            for (int i = 0; i < sample_rate / N && first < 0; i++) { energy = 0; tick(); if (energy > 1e-3) first = i * N * 1000 / sample_rate; }
            if (first < 0 || first > 100) { printf("%s, face %d: first sound after %d ms\n", speakers[s], face, first); bad++; }
            FMOD_Studio_EventInstance_Stop(in, 1);
            FMOD_Studio_EventInstance_Release(in);
            for (int i = 0; i < 40; i++) tick();
        }
    /* Events inside another follow its parameters. */
    FMOD_Studio_System_GetEvent(sys, "event:/music/lvl9/main", &d);
    FMOD_Studio_EventDescription_CreateInstance(d, &in);
    FMOD_Studio_EventInstance_Start(in);
    for (int v = 1; v >= 0; v--) {
        int inner = 0, wrong = 0;
        FMOD_Studio_EventInstance_SetParameterValue(in, "layer1", v);
        for (int i = 0; i < 5 * sample_rate / N; i++) tick();
        for (int k = 0; k < INSTANCES; k++) {
            if (!I[k].used || !I[k].parent) continue;
            for (int q = 0; q < I[k].e->params.n; q++)
                if (!strcmp(D.text + D.param[I[k].e->params.at + q].name, "layer1")) { inner++; wrong += I[k].now[q] != v; }
        }
        if (!inner || wrong) { printf("%d of %d events inside lvl9/main do not follow layer1 = %d\n", wrong, inner, v); bad++; }
    }
    FMOD_Studio_EventInstance_Stop(in, 1);
    FMOD_Studio_EventInstance_Release(in);
    tick();
    /* Anything started, paused, stopped and let go in any order leaves nothing behind, no snapshot either. */
    void *held[60] = {0}, *bus = NULL;
    FMOD_Studio_System_GetBus(sys, "bus:/gameplay_sfx", &bus);
    for (int i = 0; i < 60000; i++) {
        void **h = &held[rand() % 60];
        int what = rand() % 40;
        if (what < 4 && !*h) {
            const event_t *e = D.event + rand() % events;
            FMOD_Studio_EventDescription_CreateInstance((void *)(uintptr_t)e, h);
            at[0] = rand() % 400 - 200;
            FMOD_Studio_EventInstance_Set3DAttributes(*h, at);
            FMOD_Studio_EventInstance_Start(*h);
        } else if (what == 4) FMOD_Studio_EventInstance_SetPaused(*h, rand() & 1);
        else if (what == 5) FMOD_Studio_EventInstance_Start(*h);
        else if (what == 6) FMOD_Studio_EventInstance_Stop(*h, rand() & 1);
        else if (what == 7) { FMOD_Studio_EventInstance_Stop(*h, rand() & 1); FMOD_Studio_EventInstance_Release(*h); *h = NULL; }
        else if (what == 8 && !(rand() % 20)) FMOD_Studio_Bus_SetPaused(bus, rand() & 1);
        tick();
    }
    FMOD_Studio_Bus_SetPaused(bus, 0);
    for (int i = 0; i < 60; i++) { FMOD_Studio_EventInstance_Stop(held[i], 0); FMOD_Studio_EventInstance_Release(held[i]); }
    for (int i = 0; i < 60 * sample_rate / N; i++) tick();
    int kept = 0, moved_ = 0;
    for (int i = 0; i < INSTANCES; i++) if (I[i].used) { kept++; printf("left behind: %s, state %d\n", D.text + I[i].e->name, I[i].state); }
    for (int i = 0; i < PLAYS; i++) kept += P[i].live;
    for (int i = 0; i < VOICES; i++) kept += V[i].used;
    for (int i = 0; i < globals; i++) moved_ += fabsf(G[i].db - D.bus[i].volume) > 0.01f;
    if (kept || moved_) { printf("after random use: %d things left, %d buses not back to normal\n", kept, moved_); bad++; }
    printf("%d events: %d silent, %d at full level, %d without an end, %d looping ones ended early, %d problems; late blocks %u; step %.3f ms, longest %.2f\n",
           events, quiet, loud, endless, early, bad, stat_.late, tick_work * 1000 / clock_, tick_longest * 1000);
    return bad || endless;
}
