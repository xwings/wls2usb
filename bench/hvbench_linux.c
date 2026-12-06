/*
 * hvbench (WSL side): measures round-trip latency and throughput to the
 * Windows host over TCP or AF_VSOCK (Hyper-V socket), using message sizes
 * shaped like USB/IP traffic.
 *
 * Build: gcc -O2 -pthread -o hvbench-client hvbench_linux.c
 * Usage: hvbench-client tcp <host> <port> [--stream] [--quit]
 *        hvbench-client vsock <port> [--stream] [--quit]
 *
 * --stream runs the full-duplex streaming suite (USRP-like) instead of the
 * request/response suite.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/vm_sockets.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define USBIP_HDR 48 /* size of a USB/IP CMD_SUBMIT / RET_SUBMIT header */

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int try_connect(int is_vsock, const char *host, unsigned port)
{
    int fd = socket(is_vsock ? AF_VSOCK : AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    /*
     * hv_sock sizes its VMBus rings from sk_sndbuf/sk_rcvbuf at connect time
     * (default 24 KiB, max 256 KiB). HVB_BUF=<bytes> sets both before connect.
     */
    const char *b = getenv("HVB_BUF");
    if (b) {
        int v = atoi(b);
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof v);
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof v);
    }
    if (is_vsock) {
        struct sockaddr_vm a = {.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = port};
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
            return fd;
    } else {
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
        int one = 1;
        inet_pton(AF_INET, host, &a.sin_addr);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
            return fd;
    }
    int e = errno;
    close(fd);
    errno = e;
    return -1;
}

static int send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

/*
 * vsock refuses MSG_WAITALL when the request exceeds the transport's receive
 * high-water mark (hv_sock: ~16 KiB) and fails with ENOMEM, so loop instead.
 */
static int g_waitall = MSG_WAITALL;

static int recv_all(int fd, char *p, size_t n)
{
    while (n) {
        ssize_t r = recv(fd, p, n, g_waitall);
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static char *g_buf;

/* one request/response exchange; header and payload go out in a single send */
static int xfer(int fd, uint32_t req, uint32_t resp)
{
    uint32_t *hdr = (uint32_t *)g_buf;
    hdr[0] = req;
    hdr[1] = resp;
    if (send_all(fd, g_buf, 8 + req))
        return -1;
    return resp ? recv_all(fd, g_buf + 8, resp) : 0;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void latency(int fd, const char *name, uint32_t req, uint32_t resp, int iters)
{
    double *s = malloc(sizeof(double) * iters), sum = 0;
    for (int i = 0; i < iters / 10; i++)
        if (xfer(fd, req, resp)) goto fail;
    for (int i = 0; i < iters; i++) {
        double t = now_us();
        if (xfer(fd, req, resp)) goto fail;
        s[i] = now_us() - t;
        sum += s[i];
    }
    qsort(s, iters, sizeof *s, cmpd);
    printf("  %-34s min %7.1f  p50 %7.1f  p90 %7.1f  p99 %7.1f  mean %7.1f us\n", name, s[0],
           s[iters / 2], s[iters * 9 / 10], s[iters * 99 / 100], sum / iters);
    free(s);
    return;
fail:
    printf("  %-34s FAILED (%s)\n", name, strerror(errno));
    free(s);
}

/* Full-duplex streaming mode; see the matching comment in hvbench_win.c. */
#define STREAM_MAGIC 0xFFFFFFFEu
#define FRAME_DATA 0x5A5A0001u
#define FRAME_END 0x5A5A00FFu

typedef struct {
    int fd;
    uint32_t frame, duration_ms, rate_kBps;
    uint64_t sent;
    double secs;
} stream_tx_t;

/* WSL -> Windows direction: stands in for TX samples going to the radio. */
static void *stream_tx(void *p)
{
    stream_tx_t *t = p;
    char *buf = calloc(1, t->frame);
    uint32_t *h = (uint32_t *)buf, seq = 0;
    double interval = t->rate_kBps ? t->frame * 1e3 / t->rate_kBps : 0; /* us per frame */
    double start = now_us(), next = start, end = start + t->duration_ms * 1e3;

    if (!buf)
        return NULL;
    while (now_us() < end) {
        if (interval > 0) {
            while (now_us() < next)
                ;
            next += interval;
        }
        h[0] = FRAME_DATA;
        h[1] = seq++;
        if (send_all(t->fd, buf, t->frame))
            break;
        t->sent += t->frame;
    }
    t->secs = (now_us() - start) / 1e6;
    h[0] = FRAME_END;
    send_all(t->fd, buf, t->frame);
    free(buf);
    return NULL;
}

/*
 * Both directions at once with fixed-size frames, like a USRP streaming RX and
 * TX together. Reports the rate achieved each way and the receive-side stalls
 * (gaps between consecutive frames) that a radio would have to buffer through.
 */
static void stream(int fd, const char *name, uint32_t frame, uint32_t rate_kBps, uint32_t duration_ms)
{
    uint32_t hdr[4] = {STREAM_MAGIC, frame, duration_ms, rate_kBps};
    stream_tx_t t = {fd, frame, duration_ms, rate_kBps, 0, 0};
    size_t cap = 1u << 20, n = 0, over1ms = 0;
    double *gaps = malloc(cap * sizeof *gaps), first = 0, last = 0;
    char *buf = malloc(frame);
    uint64_t got = 0;
    pthread_t th;

    if (!gaps || !buf || send_all(fd, (char *)hdr, sizeof hdr))
        goto fail;
    pthread_create(&th, NULL, stream_tx, &t);

    /* Windows -> WSL direction: stands in for RX samples coming off the radio. */
    for (;;) {
        double now;
        if (recv_all(fd, buf, frame)) {
            pthread_join(th, NULL);
            goto fail;
        }
        now = now_us();
        if (((uint32_t *)buf)[0] == FRAME_END)
            break;
        if (got && n < cap)
            gaps[n++] = now - last;
        if (!got)
            first = now;
        last = now;
        got += frame;
    }
    pthread_join(th, NULL);
    qsort(gaps, n, sizeof *gaps, cmpd);
    for (size_t i = 0; i < n; i++)
        over1ms += gaps[i] > 1000;
    printf("  %-20s WSL->Win %6.1f MB/s  Win->WSL %6.1f MB/s  | Win->WSL gaps: p99.9 %6.0f us  max %6.2f ms  >1ms %zu\n",
           name, t.secs > 0 ? t.sent / t.secs / 1e6 : 0.0, last > first ? got / (last - first) : 0.0,
           n ? gaps[n * 999 / 1000] : 0.0, n ? gaps[n - 1] / 1e3 : 0.0, over1ms);
    free(gaps);
    free(buf);
    return;
fail:
    printf("  %-20s FAILED (%s)\n", name, strerror(errno));
    free(gaps);
    free(buf);
}

static void throughput(int fd, const char *name, uint32_t req, uint32_t resp, size_t total)
{
    size_t per = req > resp ? req : resp;
    int n = (int)(total / per);
    for (int i = 0; i < 4; i++)
        if (xfer(fd, req, resp)) goto fail;
    double t = now_us();
    for (int i = 0; i < n; i++)
        if (xfer(fd, req, resp)) goto fail;
    t = now_us() - t;
    printf("  %-34s %8.1f MB/s   (%.1f us per exchange)\n", name, (double)n * per / t, t / n);
    return;
fail:
    printf("  %-34s FAILED (%s)\n", name, strerror(errno));
}

int main(int argc, char **argv)
{
    int is_vsock, fd = -1, quit = 0, do_stream = 0, first_flag;
    const char *host = NULL;
    unsigned port;

    if (argc >= 3 && !strcmp(argv[1], "vsock")) {
        is_vsock = 1;
        g_waitall = 0;
        port = strtoul(argv[2], NULL, 0);
        first_flag = 3;
    } else if (argc >= 4 && !strcmp(argv[1], "tcp")) {
        is_vsock = 0;
        host = argv[2];
        port = strtoul(argv[3], NULL, 0);
        first_flag = 4;
    } else {
        fprintf(stderr, "usage: %s tcp <host> <port> [--stream] [--quit] | vsock <port> [--stream] [--quit]\n",
                argv[0]);
        return 2;
    }
    for (int i = first_flag; i < argc; i++) {
        if (!strcmp(argv[i], "--quit"))
            quit = 1;
        else if (!strcmp(argv[i], "--stream"))
            do_stream = 1;
    }

    /* the Windows side may still be starting; retry for ~10 s */
    double deadline = now_us() + 10e6;
    while ((fd = try_connect(is_vsock, host, port)) < 0 && now_us() < deadline)
        usleep(200000);
    if (fd < 0) {
        printf("%s: connect failed: %s\n", is_vsock ? "vsock" : "tcp", strerror(errno));
        return 1;
    }

    const char *label = is_vsock ? "hvsock (AF_VSOCK -> AF_HYPERV)" : "tcp (127.0.0.1, mirrored)";
    if (do_stream) {
        /* B210 sc16 = 4 bytes per complex sample; rates are per direction, both at once */
        printf("[%s] full duplex, 16 KiB frames, 5 s per rate\n", label);
        stream(fd, "unpaced (max)", 16384, 0, 5000);
        stream(fd, "92 MB/s 20MHz SISO", 16384, 92160, 5000);
        stream(fd, "184 MB/s 40MHz|2x2", 16384, 184320, 5000);
        stream(fd, "246 MB/s B210 max", 16384, 245760, 5000);
        goto done;
    }

    g_buf = malloc(8 + (8u << 20));
    memset(g_buf, 0xA5, 8 + (8u << 20));
    printf("[%s]\n", label);
    latency(fd, "round trip, 64 B / 64 B", 64, 64, 20000);
    latency(fd, "URB-like: CBW 79 B -> RET 48 B", USBIP_HDR + 31, USBIP_HDR, 20000);
    latency(fd, "URB-like: bulk IN 120 KiB", USBIP_HDR, USBIP_HDR + 120 * 1024, 2000);
    latency(fd, "URB-like: bulk IN 1 MiB", USBIP_HDR, USBIP_HDR + (1u << 20), 500);
    throughput(fd, "bulk IN 1 MiB (download)", USBIP_HDR, USBIP_HDR + (1u << 20), 1024u << 20);
    throughput(fd, "bulk OUT 1 MiB (upload)", USBIP_HDR + (1u << 20), USBIP_HDR, 1024u << 20);
    throughput(fd, "bulk IN 8 MiB (download)", USBIP_HDR, 8u << 20, 1024u << 20);

done:
    if (quit) {
        uint32_t q[2] = {0xFFFFFFFFu, 0};
        send_all(fd, (char *)q, sizeof q);
    }
    close(fd);
    return 0;
}
