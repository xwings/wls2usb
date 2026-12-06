/*
 * shmbench: layout shared by both sides of the Windows <-> WSL shared-memory
 * benchmark (shmbench_linux.c drives, shmbench_win.c follows).
 *
 * The memory is a named Windows section created through WSLg's section-backed
 * virtio-fs share (tag "wslg", microsoft/WSL WslCoreVm.cpp AddSharedMemory):
 * WSL creates it as a file on that share, sizes it with fallocate() (ftruncate
 * fails with EINVAL) and maps it with DAX; Windows opens
 * Local\WSL\<VM ID>\wslg\<name> and maps the same pages.
 */
#ifndef SHMBENCH_H
#define SHMBENCH_H

#include <stddef.h>
#include <stdint.h>

#define SHM_MAGIC 0x77327573686d3031ULL
#define SHM_LINE 64
#define SHM_NSLOTS 256
#define SHM_SLOT (64 * 1024)
#define SHM_LAT_ROUNDS 200000
#define SHM_CTL_SIZE 4096
#define SHM_RING_OFF(i) (SHM_CTL_SIZE + (size_t)(i) * SHM_NSLOTS * SHM_SLOT) /* 0: WSL->Windows, 1: back */
#define SHM_SIZE (SHM_CTL_SIZE + 2 * (size_t)SHM_NSLOTS * SHM_SLOT)

enum { PH_HELLO = 1, PH_LAT, PH_G2H, PH_H2G, PH_DUPLEX, PH_DONE };

typedef struct { /* one value per cache line: no false sharing between the sides */
    volatile uint64_t v;
    char pad[SHM_LINE - sizeof(uint64_t)];
} shm_line_t;

typedef struct {
    shm_line_t head; /* slots produced */
    shm_line_t tail; /* slots consumed */
} shm_ring_t;

/* WSL starts a phase by writing `phase`, then bumping `seq`; Windows acks with ack = seq. */
typedef struct {
    shm_line_t magic, phase, seq, ack, ping, pong, slots, chunk;
    shm_ring_t ring[2];
} shm_ctl_t;

static inline uint64_t shm_load(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void shm_store(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void shm_relax(void) { __builtin_ia32_pause(); }

/* Copy `slots` chunks into ring r (producer) or out of it (consumer), spinning on the indices. */
static inline void shm_produce(char *base, shm_ctl_t *c, int r, const char *src, uint64_t slots, uint32_t chunk)
{
    for (uint64_t i = 0; i < slots; i++) {
        while (i - shm_load(&c->ring[r].tail.v) >= SHM_NSLOTS)
            shm_relax();
        __builtin_memcpy(base + SHM_RING_OFF(r) + (i % SHM_NSLOTS) * SHM_SLOT, src, chunk);
        shm_store(&c->ring[r].head.v, i + 1);
    }
}

static inline void shm_consume(char *base, shm_ctl_t *c, int r, char *dst, uint64_t slots, uint32_t chunk)
{
    for (uint64_t i = 0; i < slots; i++) {
        while (shm_load(&c->ring[r].head.v) == i)
            shm_relax();
        __builtin_memcpy(dst, base + SHM_RING_OFF(r) + (i % SHM_NSLOTS) * SHM_SLOT, chunk);
        shm_store(&c->ring[r].tail.v, i + 1);
    }
}

#endif
