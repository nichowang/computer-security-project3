#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define BUFSIZE (256 * 1024 * 1024)  // 256MB
#define LINESIZE 64
#define NSLICES 16

// eviction set - bigger than L2
#define L1LINES 512
#define L2LINES 16384
#define EVICTCNT (L2LINES + 2048)

#define NSAMPLES 1000
#define NREPS 150
#define WARMUP 2000  

static inline uint64_t rdtsc_begin() {
    uint32_t lo, hi;
    __asm__ __volatile__ (
        "lfence\n\t"
        "rdtsc\n\t"
        : "=a"(lo), "=d"(hi)
        :: "memory"
    );
    return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t rdtsc_end() {
    uint32_t lo, hi;
    __asm__ __volatile__ (
        "rdtscp\n\t"
        "mov %%eax, %0\n\t"
        "mov %%edx, %1\n\t"
        "lfence\n\t"
        : "=r"(lo), "=r"(hi)
        :: "%rax", "%rbx", "%rcx", "%rdx", "memory"
    );
    return ((uint64_t)hi << 32) | lo;
}

static inline void maccess(void *p) {
    __asm__ __volatile__ (
        "movq (%0), %%rax\n"
        :
        : "r" (p)
        : "rax", "memory"
    );
}

typedef struct {
    int offset;
    double avg;
} result;

int cmpavg(const void *a, const void *b) {
    result *ra = (result *)a;
    result *rb = (result *)b;
    if (ra->avg < rb->avg) return -1;
    if (ra->avg > rb->avg) return 1;
    return 0;
}

int cmpu64(const void *a, const void *b) {
    uint64_t va = *(uint64_t*)a;
    uint64_t vb = *(uint64_t*)b;
    if (va < vb) return -1;
    if (va > vb) return 1;
    return 0;
}

// measure LLC access latency
uint64_t measure(char *target, char **evset, int evsz) {
    uint64_t start, end;
    maccess(target);
    for (int i = 0; i < evsz; i++) {
        maccess(evset[i]);
    }

    start = rdtsc_begin();
    maccess(target);
    end = rdtsc_end();

    return end - start;
}

int main() {
    char *buf = mmap(NULL, BUFSIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (buf == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    memset(buf, 0x42, BUFSIZE);

    // setup eviction set
    char **evset = malloc(EVICTCNT * sizeof(char *));
    if (!evset) {
        perror("malloc");
        munmap(buf, BUFSIZE);
        return 1;
    }

    size_t evstart = 128 * 1024 * 1024;
    for (int i = 0; i < EVICTCNT; i++) {
        size_t off = evstart + (i * LINESIZE);
        if (off >= BUFSIZE) {
            off = evstart + ((i % 1000) * LINESIZE);
        }
        evset[i] = buf + off;
    }

    // warmup to avoid CPU freq change
    volatile uint64_t dummy = 0;
    for (int i = 0; i < WARMUP; i++) {
        for (int j = 0; j < 1000; j++) {
            dummy += rdtsc_begin();
            maccess(buf + (j * LINESIZE));
        }
    }

    // drop initial measurements
    for (int w = 0; w < 100; w++) {
        for (int s = 0; s < NSLICES; s++) {
            char *tgt = buf + (w * NSLICES + s) * LINESIZE;
            measure(tgt, evset, EVICTCNT);
        }
    }

    result res[NSLICES];

    for (int off = 0; off < NSLICES; off++) {
        res[off].offset = off;

        uint64_t total = 0;
        int cnt = 0;

        // use pattern that 16 consecutive lines map to different slices
        for (int s = 0; s < NSAMPLES; s++) {
            size_t aoff = (s * NSLICES + off) * LINESIZE;
            if (aoff >= evstart) continue;

            char *tgt = buf + aoff;
            uint64_t times[NREPS];

            for (int r = 0; r < NREPS; r++) {
                times[r] = measure(tgt, evset, EVICTCNT);
            }

            qsort(times, NREPS, sizeof(uint64_t), cmpu64);

            // use middle 50% to avoid outliers
            uint64_t sum = 0;
            int n = 0;
            for (int i = NREPS / 4; i < 3 * NREPS / 4; i++) {
                if (times[i] < 300 && times[i] > 20) {
                    sum += times[i];
                    n++;
                }
            }

            if (n > 0) {
                total += sum / n;
                cnt++;
            }
        }

        if (cnt > 0) {
            res[off].avg = (double)total / cnt;
        } else {
            res[off].avg = 9999.0;
        }

        printf("offset %d: %.2f\n", off, res[off].avg);
    }

    qsort(res, NSLICES, sizeof(result), cmpavg);

    // lowest latency = local LLC slice
    int best = res[0].offset;

    printf("\nbest offset = %d\n", best);
    printf("\n10 addresses:\n");
    // generate addresses using 16-slice pattern
    for (int i = 0; i < 10; i++) {
        size_t addr = (i * NSLICES + best) * LINESIZE;
        printf("%p\n", (void*)(buf + addr));
    }

    munmap(buf, BUFSIZE);
    free(evset);

    return 0;
}
