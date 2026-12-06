/*
 * hvbench (Windows side): echo-style server used to compare transports
 * between WSL2 and the Windows host.
 *
 *   - TCP on 127.0.0.1:<port>  (what usbipd-win effectively uses in mirrored mode)
 *   - AF_HYPERV bound to <wsl-vm-id> + vsock service GUID for <port>
 *     (WSL guest connects with AF_VSOCK, CID 2, same port)
 *
 * Protocol: client sends {u32 req_len, u32 resp_len} + req_len bytes,
 * server answers with resp_len bytes. req_len == 0xFFFFFFFF -> quit.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -static -o hvbench.exe hvbench_win.c -lws2_32
 * Usage: hvbench.exe <wsl-vm-id|-> <port> [idle-timeout-seconds]
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef AF_HYPERV
#define AF_HYPERV 34
#endif
#define HV_PROTOCOL_RAW 1

typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV;

#define MAX_MSG (16u << 20)

static volatile LONG g_last_activity;
static DWORD g_idle_ms = 60000;

static int parse_guid(const char *s, GUID *g)
{
    unsigned int d1, d2, d3, b[8];
    if (*s == '{')
        s++;
    if (sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3],
               &b[4], &b[5], &b[6], &b[7]) != 11)
        return -1;
    g->Data1 = d1;
    g->Data2 = (USHORT)d2;
    g->Data3 = (USHORT)d3;
    for (int i = 0; i < 8; i++)
        g->Data4[i] = (UCHAR)b[i];
    return 0;
}

static int recv_all(SOCKET s, char *buf, size_t len)
{
    while (len) {
        int n = recv(s, buf, len > (1u << 30) ? (1 << 30) : (int)len, 0);
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_all(SOCKET s, const char *buf, size_t len)
{
    while (len) {
        int n = send(s, buf, len > (1u << 30) ? (1 << 30) : (int)len, 0);
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/*
 * Full-duplex streaming mode, shaped like a USRP: after the header
 * {STREAM_MAGIC, frame_size} the client sends {duration_ms, rate_kBps}.
 * Both sides then send fixed-size frames for duration_ms (paced to rate_kBps
 * per direction, 0 = as fast as possible) and finish with a FRAME_END frame.
 */
#define STREAM_MAGIC 0xFFFFFFFEu
#define FRAME_DATA 0x5A5A0001u
#define FRAME_END 0x5A5A00FFu

static double qpc_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e6 / (double)freq.QuadPart;
}

typedef struct {
    SOCKET s;
    uint32_t frame, duration_ms, rate_kBps;
    uint64_t sent;
    double secs;
} stream_tx_t;

/* Windows -> WSL direction: stands in for RX samples coming off the radio. */
static DWORD WINAPI stream_tx(LPVOID p)
{
    stream_tx_t *t = p;
    char *buf = calloc(1, t->frame);
    uint32_t *h = (uint32_t *)buf, seq = 0;
    double interval = t->rate_kBps ? t->frame * 1e3 / t->rate_kBps : 0; /* us per frame */
    double start = qpc_us(), next = start, end = start + t->duration_ms * 1e3;

    if (!buf)
        return 1;
    while (qpc_us() < end) {
        if (interval > 0) {
            while (qpc_us() < next)
                YieldProcessor();
            next += interval;
        }
        h[0] = FRAME_DATA;
        h[1] = seq++;
        if (send_all(t->s, buf, t->frame))
            break;
        t->sent += t->frame;
    }
    t->secs = (qpc_us() - start) / 1e6;
    h[0] = FRAME_END;
    send_all(t->s, buf, t->frame);
    free(buf);
    return 0;
}

static void stream_mode(SOCKET c, uint32_t frame)
{
    uint32_t prm[2];
    stream_tx_t t = {0};
    uint64_t got = 0;
    double first = 0, last = 0, maxgap = 0;
    int big = 8 << 20;
    char *buf;
    HANDLE th;

    if (recv_all(c, (char *)prm, sizeof prm) || frame < 16 || frame > MAX_MSG || !(buf = malloc(frame)))
        return;
    setsockopt(c, SOL_SOCKET, SO_SNDBUF, (char *)&big, sizeof big);
    setsockopt(c, SOL_SOCKET, SO_RCVBUF, (char *)&big, sizeof big);
    t.s = c;
    t.frame = frame;
    t.duration_ms = prm[0];
    t.rate_kBps = prm[1];
    th = CreateThread(NULL, 0, stream_tx, &t, 0, NULL);

    /* WSL -> Windows direction: stands in for TX samples going to the radio. */
    for (;;) {
        double now;
        if (recv_all(c, buf, frame))
            break;
        now = qpc_us();
        if (((uint32_t *)buf)[0] == FRAME_END)
            break;
        if (got && now - last > maxgap)
            maxgap = now - last;
        if (!got)
            first = now;
        last = now;
        got += frame;
    }
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    InterlockedExchange(&g_last_activity, (LONG)GetTickCount());
    fprintf(stderr,
            "[stream] frame %u, target %.0f MB/s each way | win->wsl sent %.1f MB/s | wsl->win recv %.1f MB/s, max gap %.2f ms\n",
            frame, t.rate_kBps / 1e3, t.secs > 0 ? t.sent / t.secs / 1e6 : 0.0,
            last > first ? got / (last - first) : 0.0, maxgap / 1e3);
    free(buf);
}

static void serve_conn(SOCKET c)
{
    char *buf = malloc(MAX_MSG);
    uint32_t hdr[2];

    if (!buf)
        return;
    for (;;) {
        if (recv_all(c, (char *)hdr, sizeof hdr))
            break;
        InterlockedExchange(&g_last_activity, (LONG)GetTickCount());
        if (hdr[0] == 0xFFFFFFFFu) {
            fprintf(stderr, "quit requested\n");
            ExitProcess(0);
        }
        if (hdr[0] == STREAM_MAGIC) {
            stream_mode(c, hdr[1]);
            continue;
        }
        if (hdr[0] > MAX_MSG || hdr[1] > MAX_MSG)
            break;
        if (hdr[0] && recv_all(c, buf, hdr[0]))
            break;
        if (hdr[1] && send_all(c, buf, hdr[1]))
            break;
    }
    free(buf);
}

typedef struct {
    SOCKET ls;
    const char *tag;
    int is_tcp;
} listener_t;

static DWORD WINAPI listen_thread(LPVOID p)
{
    listener_t *l = p;
    for (;;) {
        SOCKET c = accept(l->ls, NULL, NULL);
        if (c == INVALID_SOCKET) {
            fprintf(stderr, "[%s] accept failed: %d\n", l->tag, WSAGetLastError());
            return 1;
        }
        if (l->is_tcp) {
            int one = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (char *)&one, sizeof one);
        }
        fprintf(stderr, "[%s] client connected\n", l->tag);
        serve_conn(c);
        closesocket(c);
        fprintf(stderr, "[%s] client disconnected\n", l->tag);
    }
}

int main(int argc, char **argv)
{
    WSADATA wsa;
    listener_t tcp = {INVALID_SOCKET, "tcp", 1}, hv = {INVALID_SOCKET, "hvsock", 0};
    unsigned long port;

    if (argc < 3) {
        fprintf(stderr, "usage: %s <wsl-vm-id|-> <port> [idle-timeout-seconds]\n", argv[0]);
        return 2;
    }
    port = strtoul(argv[2], NULL, 0);
    if (argc > 3)
        g_idle_ms = (DWORD)strtoul(argv[3], NULL, 0) * 1000;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

    /* TCP on loopback only: no firewall prompt, mirrors usbipd-win in mirrored mode. */
    tcp.ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    {
        struct sockaddr_in sin = {0};
        sin.sin_family = AF_INET;
        sin.sin_port = htons((u_short)port);
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(tcp.ls, (struct sockaddr *)&sin, sizeof sin) || listen(tcp.ls, 4)) {
            fprintf(stderr, "[tcp] bind/listen 127.0.0.1:%lu failed: %d\n", port, WSAGetLastError());
            closesocket(tcp.ls);
            tcp.ls = INVALID_SOCKET;
        }
    }

    if (strcmp(argv[1], "-") != 0) {
        SOCKADDR_HV a;
        memset(&a, 0, sizeof a);
        a.Family = AF_HYPERV;
        if (parse_guid(argv[1], &a.VmId)) {
            fprintf(stderr, "bad VM id: %s\n", argv[1]);
            return 2;
        }
        /* Linux vsock port N <-> service GUID N-facb-11e6-bd58-64006a7986d3 */
        a.ServiceId.Data1 = (unsigned long)port;
        a.ServiceId.Data2 = 0xfacb;
        a.ServiceId.Data3 = 0x11e6;
        memcpy(a.ServiceId.Data4, "\xbd\x58\x64\x00\x6a\x79\x86\xd3", 8);

        hv.ls = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
        if (hv.ls == INVALID_SOCKET) {
            fprintf(stderr, "[hvsock] socket() failed: %d\n", WSAGetLastError());
        } else if (bind(hv.ls, (struct sockaddr *)&a, sizeof a) || listen(hv.ls, 4)) {
            fprintf(stderr, "[hvsock] bind/listen failed: %d\n", WSAGetLastError());
            closesocket(hv.ls);
            hv.ls = INVALID_SOCKET;
        }
    }

    if (tcp.ls == INVALID_SOCKET && hv.ls == INVALID_SOCKET)
        return 1;
    if (tcp.ls != INVALID_SOCKET)
        CreateThread(NULL, 0, listen_thread, &tcp, 0, NULL);
    if (hv.ls != INVALID_SOCKET)
        CreateThread(NULL, 0, listen_thread, &hv, 0, NULL);

    fprintf(stderr, "READY tcp=%s hvsock=%s port=%lu\n", tcp.ls != INVALID_SOCKET ? "yes" : "no",
            hv.ls != INVALID_SOCKET ? "yes" : "no", port);
    InterlockedExchange(&g_last_activity, (LONG)GetTickCount());
    for (;;) {
        Sleep(500);
        if (GetTickCount() - (DWORD)g_last_activity > g_idle_ms) {
            fprintf(stderr, "idle timeout, exiting\n");
            return 0;
        }
    }
}
