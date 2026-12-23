/*
 * fasttest: checks a libusb implementation against the agent's emulated
 * device (1209:0001) and measures it: descriptors, control and bulk transfers,
 * a timeout and cancellation on EP2 (which holds IN transfers until they are
 * cancelled), the event-handling API, then round trips and streaming
 * throughput. The same program runs on the fast path and on the real libusb
 * (device attached over USB/IP):
 *
 *   linux/fasttest                                  # fast path, once `wsl2usb up` installed it
 *   LD_LIBRARY_PATH=linux/fastpath linux/fasttest   # fast path, the build in this tree
 *   sudo linux/wsl2usb attach emu-1 && sudo linux/wsl2usb native linux/fasttest   # usbfs over USB/IP
 *
 *   fasttest [--secs S]    (seconds per throughput run, default 2)
 *
 * Exit status 0 when every check passed.
 */
#define _GNU_SOURCE
#include <libusb-1.0/libusb.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VID 0x1209
#define PID 0x0001
#define CHUNK 16384
#define DEPTH 32
#define ROUNDS 20000

static int g_failed;
static libusb_context *g_ctx;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-4s %s%s%s\n", ok ? "ok" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    g_failed |= !ok;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void report(const char *name, double *us, int n)
{
    qsort(us, (size_t)n, sizeof *us, cmpd);
    printf("  %-30s p50 %7.1f us  p99 %7.1f us  max %8.1f us\n", name, us[n / 2], us[n * 99 / 100], us[n - 1]);
}

/* The emulated device's configuration (agent/dev_emu.c): one interface with
 * bulk EP1 OUT, EP1 IN and EP2 IN of 1024-byte packets, each followed by a
 * SuperSpeed endpoint companion (16-packet bursts on EP1). */
static void config_tests(libusb_device *dev)
{
    static const uint8_t addr[3] = {0x01, 0x81, 0x82};
    struct libusb_config_descriptor *c;
    struct libusb_ss_endpoint_companion_descriptor *comp;
    uint8_t ports[8];
    int r = libusb_get_active_config_descriptor(dev, &c), ok;

    check(!r, "configuration descriptor", r ? libusb_error_name(r) : NULL);
    if (r)
        return;
    ok = c->bConfigurationValue == 1 && c->bNumInterfaces == 1 && c->interface[0].num_altsetting == 1 &&
         c->interface[0].altsetting[0].bNumEndpoints == 3;
    for (int i = 0; ok && i < 3; i++) {
        const struct libusb_endpoint_descriptor *ep = &c->interface[0].altsetting[0].endpoint[i];
        ok = ep->bEndpointAddress == addr[i] && ep->wMaxPacketSize == 1024 && ep->extra_length == 6 &&
             ep->extra[1] == LIBUSB_DT_SS_ENDPOINT_COMPANION;
    }
    check(ok, "interface and endpoints", NULL);
    r = ok ? libusb_get_ss_endpoint_companion_descriptor(g_ctx, &c->interface[0].altsetting[0].endpoint[1], &comp)
           : LIBUSB_ERROR_NOT_FOUND;
    check(!r && comp->bMaxBurst == 15, "SuperSpeed endpoint companion", r ? libusb_error_name(r) : NULL);
    if (!r)
        libusb_free_ss_endpoint_companion_descriptor(comp);
    libusb_free_config_descriptor(c);
    r = libusb_get_max_packet_size(dev, 0x81);
    check(r == 1024, "max packet size", r < 0 ? libusb_error_name(r) : NULL);
    r = libusb_get_port_numbers(dev, ports, sizeof ports);
    check(r >= 1, "port numbers", r < 0 ? libusb_error_name(r) : NULL);
}

static libusb_device_handle *open_emulated(void)
{
    libusb_device **list;
    libusb_device_handle *h = NULL;
    ssize_t n = libusb_get_device_list(g_ctx, &list);
    char detail[96];

    snprintf(detail, sizeof detail, "%zd device(s)", n);
    check(n >= 0, "list devices", detail);
    for (ssize_t i = 0; i < n && !h; i++) {
        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) || d.idVendor != VID || d.idProduct != PID)
            continue;
        check(d.bcdUSB == 0x0320 && d.bDeviceClass == 0xFF && d.iProduct == 2, "device descriptor", NULL);
        config_tests(list[i]);
        int r = libusb_open(list[i], &h);
        check(!r, "open", r ? libusb_error_name(r) : NULL);
        if (r)
            h = NULL;
    }
    if (n >= 0)
        libusb_free_device_list(list, 1);
    if (!h)
        check(0, "find 1209:0001", "is the agent started with --emulate, and emu-1 allowed and free?");
    return h;
}

static void LIBUSB_CALL count_cb(struct libusb_transfer *t)
{
    (*(int *)t->user_data)++;
}

/* EP2 holds IN transfers: a timeout must fire, and cancelled ones must complete as cancelled. */
static void hold_tests(libusb_device_handle *h)
{
    unsigned char buf[512];
    struct libusb_transfer *t[2];
    int got = -1, done = 0, r;
    double t0 = now(), ms;
    char detail[96];

    r = libusb_bulk_transfer(h, 0x82, buf, sizeof buf, &got, 30);
    ms = (now() - t0) * 1e3;
    snprintf(detail, sizeof detail, "%s after %.0f ms, %d bytes", libusb_error_name(r), ms, got);
    check(r == LIBUSB_ERROR_TIMEOUT && got == 0 && ms >= 25 && ms < 1000, "bulk IN timeout (30 ms)", detail);

    for (int i = 0; i < 2; i++) {
        t[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(t[i], h, 0x82, malloc(512), 512, count_cb, &done, 0);
        r = libusb_submit_transfer(t[i]);
        check(!r, "submit held transfer", r ? libusb_error_name(r) : NULL);
    }
    for (int i = 0; i < 2; i++)
        libusb_cancel_transfer(t[i]);
    for (t0 = now(); done < 2 && now() - t0 < 2;) {
        struct timeval tv = {0, 100000};
        libusb_handle_events_timeout(g_ctx, &tv);
    }
    snprintf(detail, sizeof detail, "%d of 2 completed, statuses %d %d", done, t[0]->status, t[1]->status);
    check(done == 2 && t[0]->status == LIBUSB_TRANSFER_CANCELLED && t[1]->status == LIBUSB_TRANSFER_CANCELLED,
          "cancel pending transfers", detail);
    for (int i = 0; i < 2; i++) {
        free(t[i]->buffer);
        libusb_free_transfer(t[i]);
    }
}

static double g_handler_returned;
static int g_holding;    /* holder_thread has the event lock ... */
static double g_held_at; /* ... since then */

static void *event_thread(void *arg)
{
    struct timeval tv = {5, 0};

    (void)arg;
    libusb_handle_events_timeout_completed(g_ctx, &tv, NULL);
    g_handler_returned = now();
    return NULL;
}

static void *holder_thread(void *arg) /* holds the event lock for 50 ms */
{
    (void)arg;
    libusb_lock_events(g_ctx);
    g_held_at = now();
    __atomic_store_n(&g_holding, 1, __ATOMIC_RELEASE);
    usleep(50000);
    libusb_unlock_events(g_ctx);
    return NULL;
}

/* The lower-level event lock API, an idle event handler returning when
 * interrupted, and waiting for the event lock while holding the event waiters
 * lock, which libusb's own locks allow. */
static void event_tests(void)
{
    struct timeval zero = {0, 0};
    char detail[64];
    pthread_t th;
    double t0, ms;
    int r = libusb_try_lock_events(g_ctx);

    check(!r && libusb_event_handler_active(g_ctx) && !libusb_handle_events_locked(g_ctx, &zero), "event lock", NULL);
    if (!r)
        libusb_unlock_events(g_ctx);
    check(!libusb_event_handler_active(g_ctx), "event lock released", NULL);
    t0 = now();
    if (pthread_create(&th, NULL, event_thread, NULL)) {
        check(0, "interrupt event handler", "cannot start a thread");
        return;
    }
    usleep(50000);
    libusb_interrupt_event_handler(g_ctx);
    pthread_join(th, NULL);
    snprintf(detail, sizeof detail, "returned after %.0f ms", (g_handler_returned - t0) * 1e3);
    check(g_handler_returned - t0 < 1, "interrupt event handler", detail);

    if (pthread_create(&th, NULL, holder_thread, NULL)) {
        check(0, "contended event lock", "cannot start a thread");
        return;
    }
    alarm(10); /* a deadlock ends the program here (SIGALRM) */
    while (!__atomic_load_n(&g_holding, __ATOMIC_ACQUIRE))
        usleep(1000);
    libusb_lock_event_waiters(g_ctx);
    libusb_lock_events(g_ctx); /* the holder's unlock must get through while we hold the waiters lock */
    ms = (now() - g_held_at) * 1e3;
    libusb_unlock_event_waiters(g_ctx);
    libusb_unlock_events(g_ctx);
    pthread_join(th, NULL);
    alarm(0);
    snprintf(detail, sizeof detail, "got it %.0f ms after the holder", ms);
    check(ms >= 45 && ms < 1000, "contended event lock", detail);
}

static void basic_tests(libusb_device_handle *h)
{
    unsigned char buf[CHUNK];
    char str[64], detail[96];
    int r, got = 0, pattern_ok = 1;

    r = libusb_claim_interface(h, 0);
    check(!r, "claim interface 0", r ? libusb_error_name(r) : NULL);
    r = libusb_get_string_descriptor_ascii(h, 2, (unsigned char *)str, sizeof str);
    check(r > 0 && !strcmp(str, "Emulated loopback device"), "product string", r > 0 ? str : libusb_error_name(r));
    r = libusb_control_transfer(h, 0x80, LIBUSB_REQUEST_GET_STATUS, 0, 0, buf, 2, 1000);
    check(r == 2, "control GET_STATUS", r < 0 ? libusb_error_name(r) : NULL);
    r = libusb_control_transfer(h, 0x40, 0x42, 0, 0, NULL, 0, 1000); /* vendor request: the device stalls */
    check(r == LIBUSB_ERROR_PIPE, "control stall", libusb_error_name(r));

    memset(buf, 0x3c, sizeof buf);
    r = libusb_bulk_transfer(h, 0x01, buf, CHUNK, &got, 1000);
    snprintf(detail, sizeof detail, "%s, %d bytes", libusb_error_name(r), got);
    check(!r && got == CHUNK, "bulk OUT 16 KiB", detail);
    r = libusb_bulk_transfer(h, 0x81, buf, CHUNK, &got, 1000);
    for (int i = 0; i < got && pattern_ok; i++) /* the device's IN payload: i * 7 + (i >> 8) */
        pattern_ok = buf[i] == (unsigned char)(i * 7 + (i >> 8));
    snprintf(detail, sizeof detail, "%s, %d bytes, data %s", libusb_error_name(r), got, pattern_ok ? "ok" : "wrong");
    check(!r && got == CHUNK && pattern_ok, "bulk IN 16 KiB", detail);
    r = libusb_clear_halt(h, 0x81);
    check(!r, "clear halt", r ? libusb_error_name(r) : NULL);
}

static void latency_tests(libusb_device_handle *h)
{
    double *us = malloc(ROUNDS * sizeof *us);
    unsigned char buf[512];
    int got;

    for (int i = 0; i < ROUNDS; i++) {
        double t = now();
        libusb_control_transfer(h, 0x80, LIBUSB_REQUEST_GET_STATUS, 0, 0, buf, 2, 1000);
        us[i] = (now() - t) * 1e6;
    }
    report("control GET_STATUS", us, ROUNDS);
    for (int i = 0; i < ROUNDS; i++) {
        double t = now();
        libusb_bulk_transfer(h, 0x81, buf, sizeof buf, &got, 1000);
        us[i] = (now() - t) * 1e6;
    }
    report("bulk IN 512 B, one at a time", us, ROUNDS);
    free(us);
}

typedef struct {
    unsigned long long bytes;
    int pending, stop, errors;
} stream_t;

static void LIBUSB_CALL stream_cb(struct libusb_transfer *t)
{
    stream_t *s = t->user_data;

    if (t->status == LIBUSB_TRANSFER_COMPLETED)
        s->bytes += (unsigned)t->actual_length;
    else
        s->errors++;
    if (s->stop || t->status != LIBUSB_TRANSFER_COMPLETED || libusb_submit_transfer(t))
        s->pending--;
}

/* DEPTH transfers of CHUNK bytes in flight per direction, resubmitted from the callbacks. */
static void stream_test(libusb_device_handle *h, int in, int out, double secs)
{
    struct libusb_transfer *t[2 * DEPTH];
    stream_t s[2] = {{0}, {0}};
    unsigned long long bytes[2];
    int n = 0;
    double t0, dt;
    char detail[128];

    for (int dir = 0; dir < 2; dir++) {
        if (!(dir ? out : in))
            continue;
        for (int i = 0; i < DEPTH; i++, n++) {
            t[n] = libusb_alloc_transfer(0);
            libusb_fill_bulk_transfer(t[n], h, dir ? 0x01 : 0x81, calloc(1, CHUNK), CHUNK, stream_cb, &s[dir], 0);
            if (!libusb_submit_transfer(t[n]))
                s[dir].pending++;
        }
    }
    for (t0 = now(); now() - t0 < secs;) {
        struct timeval tv = {0, 100000};
        libusb_handle_events_timeout(g_ctx, &tv);
    }
    dt = now() - t0;
    bytes[0] = s[0].bytes, bytes[1] = s[1].bytes;
    s[0].stop = s[1].stop = 1;
    while (s[0].pending || s[1].pending) {
        struct timeval tv = {0, 100000};
        libusb_handle_events_timeout(g_ctx, &tv);
    }
    if (in && out)
        snprintf(detail, sizeof detail, "IN %.0f MB/s, OUT %.0f MB/s", bytes[0] / dt / 1e6, bytes[1] / dt / 1e6);
    else
        snprintf(detail, sizeof detail, "%s %.0f MB/s", in ? "IN" : "OUT", bytes[in ? 0 : 1] / dt / 1e6);
    printf("  %-30s %s (%d x %d KiB in flight)\n", in && out ? "full duplex" : in ? "bulk IN" : "bulk OUT", detail,
           DEPTH, CHUNK / 1024);
    if (s[0].errors || s[1].errors)
        check(0, "streaming", "transfers failed");
    for (int i = 0; i < n; i++) {
        free(t[i]->buffer);
        libusb_free_transfer(t[i]);
    }
}

int main(int argc, char **argv)
{
    const struct libusb_version *v;
    libusb_device_handle *h;
    double secs = 2;
    int r;

    if (argc == 3 && !strcmp(argv[1], "--secs"))
        secs = atof(argv[2]);
    else if (argc != 1) {
        fprintf(stderr, "usage: fasttest [--secs S]\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if ((r = libusb_init(&g_ctx))) {
        fprintf(stderr, "libusb_init: %s\n", libusb_error_name(r));
        return 1;
    }
    v = libusb_get_version();
    printf("libusb %u.%u.%u%s%s\n", v->major, v->minor, v->micro, v->describe[0] ? " - " : "", v->describe);
    if (!(h = open_emulated())) {
        libusb_exit(g_ctx);
        return 1;
    }
    basic_tests(h);
    hold_tests(h);
    event_tests();
    latency_tests(h);
    stream_test(h, 1, 0, secs);
    stream_test(h, 0, 1, secs);
    stream_test(h, 1, 1, secs);
    libusb_release_interface(h, 0);
    libusb_close(h);
    libusb_exit(g_ctx);
    printf("%s\n", g_failed ? "FAILED" : "PASS");
    return g_failed;
}
