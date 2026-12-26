/* Owns the sound device for runtime/audio.c: reads stereo 16-bit sound from standard input and plays it at 48 kHz.
 *
 * Usage: player 32000|24000
 *
 * On Onion the device belongs to its audio server, and libpadsp.so (preloaded by audio.c) turns /dev/dsp into a
 * connection to it. That library needs the system's own C library, so this is a process apart from the game. It ends when
 * the game closes the pipe. For tests, MIYOO_DSP names a file to write to instead. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/soundcard.h>
#include <unistd.h>

enum { IN = 256, OUT = IN * 2, TAPS = 16 };

int main(int argc, char **argv) {
    int from = argc > 1 ? atoi(argv[1]) : 0, up = from == 24000 ? 2 : 3, down = from == 24000 ? 1 : 2; /* output and input samples in a round */
    if (from != 32000 && from != 24000) return 2;
    const char *path = getenv("MIYOO_DSP");
    int first = open("/dev/null", O_RDONLY); /* libpadsp.so crashes if the sound device is the first file a program opens */
    if (first > 0) close(first);
    int fd = open(path ? path : "/dev/dsp", O_WRONLY | (path ? O_CREAT | O_TRUNC : 0), 0644);
    if (fd < 0) { printf("AUDIO player: cannot open the sound device: %s\n", strerror(errno)); return 1; }
    if (!path) {
        int fragment = 4 << 16 | 11, format = AFMT_S16_LE, channels = 2, rate = 48000; /* 4 parts of 2 KB: 43 ms */
        int a = ioctl(fd, SNDCTL_DSP_SETFRAGMENT, &fragment), b = ioctl(fd, SNDCTL_DSP_SETFMT, &format);
        int c = ioctl(fd, SNDCTL_DSP_CHANNELS, &channels), d = ioctl(fd, SNDCTL_DSP_SPEED, &rate);
        audio_buf_info info = {0};
        int e = ioctl(fd, SNDCTL_DSP_GETOSPACE, &info);
        printf("AUDIO player: fragment %d, format %d (%#x), channels %d (%d), rate %d (%d), buffer %d (%d bytes)\n", a, b, format, c, channels, d, rate, e, info.bytes);
        if (format != AFMT_S16_LE || channels != 2 || rate != 48000) printf("AUDIO player: the device answered with another format\n");
    }
    struct sched_param sp = {.sched_priority = 10};
    sched_setscheduler(0, SCHED_RR, &sp);
    fflush(stdout);
    mlockall(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT); /* small, and must not wait for the card */
    float filter[3][TAPS]; /* one for each place an output sample can have between two input samples */
    for (int p = 0; p < up; p++) {
        float sum = 0;
        for (int k = 0; k < TAPS; k++) {
            float x = k - (TAPS / 2 - 1) - (float)(p * down % up) / up, a = (float)M_PI * x * 0.92f;
            filter[p][k] = (fabsf(x) < 1e-6f ? 1 : sinf(a) / a) * (0.5f + 0.5f * cosf((float)M_PI * x / (TAPS / 2 + 0.5f)));
            sum += filter[p][k];
        }
        for (int k = 0; k < TAPS; k++) filter[p][k] /= sum;
    }
    int16_t in[(TAPS + IN) * 2] = {0}, out[OUT * 2];
    for (;;) {
        char *to = (char *)(in + TAPS * 2);
        size_t left = IN * 4;
        while (left) {
            ssize_t n = read(0, to, left);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return 0;
            to += n;
            left -= n;
        }
        int made = IN * up / down;
        for (int i = 0; i < made; i++) {
            const int16_t *s = in + i * down / up * 2;
            const float *f = filter[i % up];
            float l = 0, r = 0;
            for (int k = 0; k < TAPS; k++) { l += s[k * 2] * f[k]; r += s[k * 2 + 1] * f[k]; }
            out[i * 2] = l > 32767 ? 32767 : l < -32768 ? -32768 : (int16_t)lrintf(l);
            out[i * 2 + 1] = r > 32767 ? 32767 : r < -32768 ? -32768 : (int16_t)lrintf(r);
        }
        memmove(in, in + IN * 2, TAPS * 4);
        for (const char *p = (const char *)out, *end = p + made * 4; p < end;) {
            ssize_t n = write(fd, p, end - p);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) { usleep(2000); continue; }
            if (n <= 0) { printf("AUDIO player: the sound device stopped: %s\n", strerror(errno)); return 1; }
            p += n;
        }
    }
}
