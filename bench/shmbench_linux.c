/*
 * shmbench (WSL side): creates the shared section on WSLg's virtio-fs share,
 * then measures spin-polled round trips and ring throughput to shmbench.exe in
 * each direction and full duplex, copying every chunk in and out.
 *
 *   shmbench-client <file on the mounted "wslg" share>   (see `make shm`)
 */
#define _GNU_SOURCE
#include "shmbench.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static char *g_base;
static shm_ctl_t *g_ctl;
static uint64_t g_slots;
static uint32_t g_chunk;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void *produce(void *p)
{
    char *src = malloc(SHM_SLOT);
    (void)p;
    memset(src, 0x5a, SHM_SLOT);
    shm_produce(g_base, g_ctl, 0, src, g_slots, g_chunk);
    while (shm_load(&g_ctl->ring[0].tail.v) != g_slots) /* until Windows took the last one */
        shm_relax();
    free(src);
    return NULL;
}

static void *consume(void *p)
{
    char *dst = malloc(SHM_SLOT);
    (void)p;
    shm_consume(g_base, g_ctl, 1, dst, g_slots, g_chunk);
    free(dst);
    return NULL;
}

/* Tell Windows which phase starts and wait until it is ready. */
static void start(int phase)
{
    static uint64_t seq;
    shm_store(&g_ctl->phase.v, (uint64_t)phase);
    shm_store(&g_ctl->seq.v, ++seq);
    while (shm_load(&g_ctl->ack.v) != seq)
        shm_relax();
}

static void stream(int phase, const char *name, uint32_t chunk, uint64_t bytes)
{
    pthread_t tp, tc;
    double t0, dt;

    g_chunk = chunk;
    g_slots = bytes / chunk;
    for (int r = 0; r < 2; r++)
        g_ctl->ring[r].head.v = g_ctl->ring[r].tail.v = 0;
    shm_store(&g_ctl->chunk.v, chunk);
    shm_store(&g_ctl->slots.v, g_slots);
    start(phase);
    t0 = now();
    if ((phase != PH_H2G && pthread_create(&tp, NULL, produce, NULL)) ||
        (phase != PH_G2H && pthread_create(&tc, NULL, consume, NULL))) {
        fprintf(stderr, "pthread_create failed\n");
        exit(1);
    }
    if (phase != PH_H2G)
        pthread_join(tp, NULL);
    if (phase != PH_G2H)
        pthread_join(tc, NULL);
    dt = now() - t0;
    printf("  %-16s %6u B chunks %9.0f MB/s%s\n", name, chunk, g_slots * (double)chunk / 1e6 / dt,
           phase == PH_DUPLEX ? " each way" : "");
}

int main(int argc, char **argv)
{
    double *rtt = malloc(SHM_LAT_ROUNDS * sizeof *rtt);
    int fd;

    if (argc != 2 || !rtt) {
        fprintf(stderr, "usage: shmbench-client <file on the mounted wslg share>\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open(argv[1], O_RDWR | O_CREAT, 0600);
    if (fd < 0 || fallocate(fd, 0, 0, SHM_SIZE)) {
        perror(argv[1]);
        return 1;
    }
    g_base = mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (g_base == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    g_ctl = (shm_ctl_t *)g_base;
    memset(g_ctl, 0, SHM_CTL_SIZE);
    shm_store(&g_ctl->magic.v, SHM_MAGIC);
    printf("shared section ready: %zu MiB, waiting for shmbench.exe\n", (size_t)SHM_SIZE >> 20);
    start(PH_HELLO);

    start(PH_LAT); /* WSL writes ping, Windows answers with pong */
    for (int i = 1; i <= SHM_LAT_ROUNDS; i++) {
        double t = now();
        shm_store(&g_ctl->ping.v, (uint64_t)i);
        while (shm_load(&g_ctl->pong.v) != (uint64_t)i)
            shm_relax();
        rtt[i - 1] = (now() - t) * 1e6;
    }
    qsort(rtt, SHM_LAT_ROUNDS, sizeof *rtt, cmpd);
    printf("  round trip (both sides polling)  p50 %.2f us  p99 %.2f us  p99.9 %.2f us  max %.1f us\n",
           rtt[SHM_LAT_ROUNDS / 2], rtt[SHM_LAT_ROUNDS * 99 / 100], rtt[SHM_LAT_ROUNDS * 999 / 1000],
           rtt[SHM_LAT_ROUNDS - 1]);
    for (uint32_t chunk = 16384; chunk <= SHM_SLOT; chunk *= 4) {
        stream(PH_G2H, "WSL -> Windows", chunk, 4ull << 30);
        stream(PH_H2G, "Windows -> WSL", chunk, 4ull << 30);
        stream(PH_DUPLEX, "full duplex", chunk, 4ull << 30);
    }
    shm_store(&g_ctl->phase.v, PH_DONE);
    shm_store(&g_ctl->seq.v, shm_load(&g_ctl->seq.v) + 1);
    munmap(g_base, SHM_SIZE);
    close(fd);
    free(rtt);
    return 0;
}
