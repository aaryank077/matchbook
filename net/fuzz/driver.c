/*
 * Standalone driver for fuzz_reader.c, for toolchains without libFuzzer
 * (Apple clang ships none). It generates structured inputs: mostly valid
 * frames with random field bytes, mixed with truncated frames, bad lengths,
 * unknown types and random byte flips, then calls LLVMFuzzerTestOneInput.
 *
 *   net_fuzz_driver [--seconds S] [--seed N]   run generated inputs for S seconds
 *   net_fuzz_driver --write-corpus DIR N       write N generated inputs as a libFuzzer seed corpus
 *   net_fuzz_driver FILE...                    replay inputs (e.g. a saved failure)
 *
 * On a failure (property abort or sanitizer report) the input is saved to
 * net-fuzz-failure-<seed>-<iteration>.bin and can be replayed as FILE.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "proto.h"

#if defined(__has_include)
#if __has_include(<sanitizer/common_interface_defs.h>)
#include <sanitizer/common_interface_defs.h>
#define HAVE_DEATH_CALLBACK 1
#endif
#endif

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define MAX_GEN 8192

static uint64_t rng;
static uint8_t input[MAX_GEN];
static size_t input_len;
static char failure_path[128];

static uint64_t next_u64(void) {
    uint64_t z = (rng += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static uint32_t below(uint32_t n) {
    return (uint32_t) (next_u64() % n);
}

static const uint8_t TYPES[] = {NET_LOGIN,      NET_LOGIN_ACK, NET_NEW_ORDER, NET_CANCEL,
                                NET_REPLACE,    NET_ORDER_ACK, NET_REJECT,    NET_FILL,
                                NET_CANCEL_ACK, NET_HEARTBEAT, NET_LOGOUT};

/* Appends up to cap - n bytes; returns the new length. */
static size_t gen_piece(uint8_t *buf, size_t n, size_t cap) {
    uint8_t frame[NET_MAX_FRAME];
    size_t len = 0;
    const uint32_t kind = below(100);
    if (kind < 70) { /* a valid frame: any body bytes are legal once length and type agree */
        const uint8_t t = TYPES[below(sizeof TYPES)];
        const int body = net_body_size(t);
        frame[0] = 0;
        frame[1] = (uint8_t) (1 + body);
        frame[2] = t;
        for (int i = 0; i < body; i++) frame[3 + i] = (uint8_t) next_u64();
        len = 3 + (size_t) body;
        if (t == NET_NEW_ORDER && below(2)) { /* sometimes a plausible order, to reach net_validate's paths */
            frame[15] = below(2) ? 'B' : 'S';
            memcpy(frame + 16, below(4) ? "AAPL    " : "BRK.B   ", 8);
            frame[36] = below(2) ? 'D' : 'I';
        }
    } else if (kind < 80) { /* a valid frame cut short (only at the end, or it desyncs everything after) */
        const uint8_t t = TYPES[below(sizeof TYPES)];
        const int body = net_body_size(t);
        frame[0] = 0;
        frame[1] = (uint8_t) (1 + body);
        frame[2] = t;
        len = below((uint32_t) (3 + body));
    } else if (kind < 88) { /* a header that lies: wrong length for the type, or out of range */
        const uint16_t l = (uint16_t) (below(4) ? below(600) : next_u64());
        frame[0] = (uint8_t) (l >> 8);
        frame[1] = (uint8_t) l;
        frame[2] = below(2) ? TYPES[below(sizeof TYPES)] : (uint8_t) next_u64();
        len = 3;
    } else { /* random bytes */
        len = 1 + below(16);
        for (size_t i = 0; i < len; i++) frame[i] = (uint8_t) next_u64();
    }
    if (len > cap - n) len = cap - n;
    memcpy(buf + n, frame, len);
    return n + len;
}

static size_t gen_input(uint8_t *buf, size_t cap) {
    size_t n = 0;
    const uint32_t pieces = below(4) ? below(24) : below(200);
    for (uint32_t i = 0; i < pieces && n < cap; i++) n = gen_piece(buf, n, cap);
    if (n && below(4) == 0) { /* flip a few bytes anywhere */
        const uint32_t flips = 1 + below(3);
        for (uint32_t i = 0; i < flips; i++) buf[below((uint32_t) n)] ^= (uint8_t) (1 + below(255));
    }
    return n;
}

static void save_failure(void) {
    if (!failure_path[0]) return;
    /* async-signal-safe calls only: this runs from a signal handler or a sanitizer's death callback */
    const int fd = open(failure_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        ssize_t w = write(fd, input, input_len);
        (void) w;
        close(fd);
        const char msg[] = "input saved to ";
        w = write(2, msg, sizeof msg - 1);
        w = write(2, failure_path, strlen(failure_path));
        w = write(2, "\n", 1);
    }
}

static void on_abort(int sig) {
    save_failure();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int write_corpus(const char *dir, long count) {
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        perror(dir);
        return 1;
    }
    for (long i = 0; i < count; i++) {
        input_len = gen_input(input, 1024);
        char path[1024];
        snprintf(path, sizeof path, "%s/gen-%04ld", dir, i);
        FILE *f = fopen(path, "wb");
        if (!f || fwrite(input, 1, input_len, f) != input_len || fclose(f) != 0) {
            perror(path);
            return 1;
        }
    }
    printf("wrote %ld inputs to %s\n", count, dir);
    return 0;
}

static int replay_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 1;
    }
    static uint8_t buf[1u << 20];
    const size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    LLVMFuzzerTestOneInput(buf, n);
    printf("%s: ok (%zu bytes)\n", path, n);
    return 0;
}

int main(int argc, char **argv) {
    double seconds = 10;
    uint64_t seed = (uint64_t) time(NULL);
    int nfiles = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--seconds") == 0 && i + 1 < argc) {
            seconds = atof(argv[++i]);
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--write-corpus") == 0 && i + 2 < argc) {
            rng = seed;
            return write_corpus(argv[i + 1], strtol(argv[i + 2], NULL, 10));
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "usage: %s [--seconds S] [--seed N] | --write-corpus DIR N | FILE...\n", argv[0]);
            return 2;
        } else {
            if (replay_file(argv[i]) != 0) return 1;
            nfiles++;
        }
    }
    if (nfiles) return 0;

    signal(SIGABRT, on_abort);
#ifdef HAVE_DEATH_CALLBACK
    __sanitizer_set_death_callback(save_failure);
#endif
    printf("seed %llu, %.0f s\n", (unsigned long long) seed, seconds);
    fflush(stdout);
    const time_t start = time(NULL);
    unsigned long long iters = 0, bytes = 0;
    while (difftime(time(NULL), start) < seconds) {
        for (int k = 0; k < 256; k++, iters++) {
            rng = seed ^ (iters * 0xD1B54A32D192ED03ULL); /* each iteration reproducible on its own */
            input_len = gen_input(input, sizeof input);
            snprintf(failure_path, sizeof failure_path, "net-fuzz-failure-%llu-%llu.bin",
                     (unsigned long long) seed, iters);
            LLVMFuzzerTestOneInput(input, input_len);
            bytes += input_len;
        }
    }
    printf("%llu inputs, %.1f MB, no failures\n", iters, (double) bytes / 1e6);
    return 0;
}
