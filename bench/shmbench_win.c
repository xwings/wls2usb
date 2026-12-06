/*
 * shmbench (Windows side): opens the section that shmbench-client created on
 * WSLg's share and follows its phases (see shmbench.h).
 *
 *   shmbench.exe Local\WSL\<VM ID>\wslg\<name>
 */
#include "shmbench.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *g_base;
static shm_ctl_t *g_ctl;
static uint64_t g_slots;
static uint32_t g_chunk;

static DWORD WINAPI consume(LPVOID p)
{
    char *dst = malloc(SHM_SLOT);
    (void)p;
    shm_consume(g_base, g_ctl, 0, dst, g_slots, g_chunk);
    free(dst);
    return 0;
}

static DWORD WINAPI produce(LPVOID p)
{
    char *src = malloc(SHM_SLOT);
    (void)p;
    memset(src, 0xa5, SHM_SLOT);
    shm_produce(g_base, g_ctl, 1, src, g_slots, g_chunk);
    free(src);
    return 0;
}

/* The section can be visible before WSL has sized it: retry until the view is complete. */
static int map(const wchar_t *name)
{
    for (int i = 0; i < 200; i++, Sleep(50)) {
        MEMORY_BASIC_INFORMATION mbi;
        HANDLE h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        char *v = h ? MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
        if (h)
            CloseHandle(h);
        if (v && VirtualQuery(v, &mbi, sizeof mbi) && mbi.RegionSize >= SHM_SIZE) {
            g_base = v;
            return 0;
        }
        if (v)
            UnmapViewOfFile(v);
    }
    return -1;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: shmbench.exe Local\\WSL\\<VM ID>\\wslg\\<name>\n");
        return 2;
    }
    if (map(argv[1])) {
        fprintf(stderr, "shmbench.exe: cannot map %ls (error %lu)\n", argv[1], GetLastError());
        return 1;
    }
    g_ctl = (shm_ctl_t *)g_base;
    while (shm_load(&g_ctl->magic.v) != SHM_MAGIC)
        Sleep(1);
    for (uint64_t seq = 0;;) {
        uint64_t ph;
        HANDLE tc = NULL, tp = NULL;

        while (shm_load(&g_ctl->seq.v) == seq)
            shm_relax();
        seq = shm_load(&g_ctl->seq.v);
        ph = shm_load(&g_ctl->phase.v);
        if (ph == PH_DONE)
            break;
        if (ph == PH_LAT) {
            shm_store(&g_ctl->ack.v, seq);
            for (uint64_t i = 1; i <= SHM_LAT_ROUNDS; i++) {
                while (shm_load(&g_ctl->ping.v) != i)
                    shm_relax();
                shm_store(&g_ctl->pong.v, i);
            }
            continue;
        }
        g_slots = shm_load(&g_ctl->slots.v);
        g_chunk = (uint32_t)shm_load(&g_ctl->chunk.v);
        if (((ph == PH_G2H || ph == PH_DUPLEX) && !(tc = CreateThread(NULL, 0, consume, NULL, 0, NULL))) ||
            ((ph == PH_H2G || ph == PH_DUPLEX) && !(tp = CreateThread(NULL, 0, produce, NULL, 0, NULL)))) {
            fprintf(stderr, "shmbench.exe: CreateThread failed: %lu\n", GetLastError());
            return 1;
        }
        shm_store(&g_ctl->ack.v, seq);
        if (tc) {
            WaitForSingleObject(tc, INFINITE);
            CloseHandle(tc);
        }
        if (tp) {
            WaitForSingleObject(tp, INFINITE);
            CloseHandle(tp);
        }
    }
    UnmapViewOfFile(g_base);
    return 0;
}
