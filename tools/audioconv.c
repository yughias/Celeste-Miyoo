/* Convert 16-bit WAV sound from standard input to 4-bit ADPCM on standard output.
 *
 * Usage: audioconv RATE stereo|mono [loop] < in.wav > out.adp
 * Prints "samples channels original-channels" on standard error.
 *   mono   mix stereo sound into one channel, or keep the louder one if the two would cancel out
 *   loop   the sound repeats: its end is filtered together with its start
 * Output: blocks of 256 bytes per channel (left, then right): first sample (16-bit), step index, 0, then 504 samples
 * of 4 bits in the usual IMA code. Every block can be decoded on its own. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { HALF = 32, BLOCK = 505 };
static const int steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157,
    173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
    1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635,
    13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int moves[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

static void die(const char *m) { fprintf(stderr, "audioconv: %s\n", m); exit(1); }
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static long gcd(long a, long b) { return b ? gcd(b, a % b) : a; }

static int nibble(int *value, int *index, int target) {
    int step = steps[*index], d = target - *value, code = d < 0 ? 8 : 0, got = step >> 3;
    if (d < 0) d = -d;
    for (int bit = 4, s = step; bit; bit >>= 1, s >>= 1)
        if (d >= s) { code |= bit; d -= s; got += s; }
    *value = clamp(*value + (code & 8 ? -got : got), -32768, 32767);
    *index = clamp(*index + moves[code & 7], 0, 88);
    return code;
}

/* Tries a few step sizes for the start of a block and keeps the one with the least error */
static void encode(const int16_t *s, uint8_t *out, int *index) {
    double best = 1e30;
    int start = *index, end = 0;
    for (int from = clamp(start - 12, 0, 88); from <= clamp(start + 12, 0, 88); from += 4) {
        uint8_t b[256] = {0};
        int v = s[0], i = from;
        double error = 0;
        b[0] = v & 255; b[1] = v >> 8 & 255; b[2] = i;
        for (int k = 1; k < BLOCK; k++) {
            int c = nibble(&v, &i, s[k]);
            b[4 + (k - 1) / 2] |= c << ((k - 1) & 1) * 4;
            error += (double)(v - s[k]) * (v - s[k]);
        }
        if (error < best) { best = error; end = i; memcpy(out, b, 256); }
    }
    *index = end;
}

int main(int argc, char **argv) {
    int rate_out = argc > 2 ? atoi(argv[1]) : 0, mono = argc > 2 && !strcmp(argv[2], "mono"), loop = argc > 3 && !strcmp(argv[3], "loop");
    if (rate_out < 8000 || rate_out > 48000) die("usage: audioconv RATE stereo|mono [loop] < in.wav > out.adp");
    size_t len = 0, room = 1 << 22, got;
    uint8_t *d = malloc(room);
    while (d && (got = fread(d + len, 1, room - len, stdin)) > 0)
        if ((len += got) == room) d = realloc(d, room *= 2);
    if (!d || len < 44 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) die("not a WAV file");
    int channels = 0, rate = 0, bits = 0;
    int16_t *in = NULL;
    long n = 0;
    for (size_t p = 12; p + 8 <= len;) {
        uint32_t size;
        memcpy(&size, d + p + 4, 4);
        if (!memcmp(d + p, "fmt ", 4) && p + 24 <= len) { channels = d[p + 10]; memcpy(&rate, d + p + 12, 4); bits = d[p + 22]; }
        if (!memcmp(d + p, "data", 4)) {
            if (size > len - p - 8) size = len - p - 8;
            in = (int16_t *)(void *)(d + p + 8);
            n = size;
            break;
        }
        p += 8 + (size_t)size + (size & 1);
    }
    if (!in || bits != 16 || channels < 1 || channels > 2 || rate < 8000 || rate > 96000) die("unexpected WAV format");
    n /= channels * 2;
    if (n < 1) die("empty sound");
    int original = channels;
    if (mono && channels == 2) {
        double left = 0, right = 0, both = 0;
        for (long i = 0; i < n; i++) {
            double l = in[i * 2], r = in[i * 2 + 1];
            left += l * l; right += r * r; both += (l + r) * (l + r) / 4;
        }
        int cancel = both < (left + right) / 2 * 0.1;
        for (long i = 0; i < n; i++) in[i] = cancel ? in[i * 2 + (right > left)] : (in[i * 2] + in[i * 2 + 1]) / 2;
        channels = 1;
    }
    long g = gcd(rate, rate_out), up = rate_out / g, down = rate / g, m = (n * up + down - 1) / down;
    double cut = (rate > rate_out ? (double)rate_out / rate : 1) * 0.94;
    float *filter = malloc(up * HALF * 2 * sizeof *filter);
    long blocks = (m + BLOCK - 1) / BLOCK;
    int16_t *pcm = calloc(blocks * BLOCK, 2);
    if (!filter || !pcm) die("out of memory");
    for (long p = 0; p < up; p++) { /* one low-pass filter for each position between two input samples */
        double sum = 0;
        for (int k = 0; k < HALF * 2; k++) {
            double x = k - HALF + 1 - (double)p / up, a = M_PI * x * cut, w = 0.5 + 0.5 * cos(M_PI * x / HALF);
            double v = (fabs(x) < 1e-9 ? 1 : sin(a) / a) * (fabs(x) < HALF ? w : 0);
            filter[p * HALF * 2 + k] = v;
            sum += v;
        }
        for (int k = 0; k < HALF * 2; k++) filter[p * HALF * 2 + k] /= sum;
    }
    uint8_t *out = malloc(blocks * 256 * channels);
    if (!out) die("out of memory");
    for (int c = 0; c < channels; c++) {
        for (long i = 0; i < m; i++) {
            long at = i * down / up, p = i * down % up;
            const float *f = filter + p * HALF * 2;
            float v = 0;
            for (int k = 0; k < HALF * 2; k++) {
                long j = at + k - HALF + 1;
                if (j < 0 || j >= n) { if (!loop) continue; j = ((j % n) + n) % n; }
                v += in[j * channels + c] * f[k];
            }
            pcm[i] = clamp((int)lrintf(v), -32768, 32767);
        }
        for (long i = m; i < blocks * BLOCK; i++) pcm[i] = loop ? pcm[i - m] : 0;
        int index = 20;
        for (long b = 0; b < blocks; b++) encode(pcm + b * BLOCK, out + (b * channels + c) * 256, &index);
    }
    if (fwrite(out, 256 * channels, blocks, stdout) != (size_t)blocks || fflush(stdout)) die("cannot write");
    fprintf(stderr, "%ld %d %d\n", m, channels, original);
    return 0;
}
