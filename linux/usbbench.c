/*
 * usbbench: measure a USB device through usbfs, the interface libusb (and so
 * UHD) uses. Reports control and bulk round-trip latency, then bulk IN, OUT,
 * and full-duplex throughput with many URBs in flight.
 *
 *   usbbench [--dev VID:PID] [--ep N] [--size BYTES] [--depth N] [--secs S]
 *
 * Defaults target the agent's emulated device (1209:0001, EP1).
 * Run as root, or with access to /dev/bus/usb.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int read_hex(const char *dir, const char *name, unsigned *v)
{
    char p[512], b[32];
    FILE *f;
    snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", dir, name);
    if (!(f = fopen(p, "r")))
        return -1;
    if (!fgets(b, sizeof b, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    *v = (unsigned)strtoul(b, NULL, 16);
    return 0;
}

static int read_dec(const char *dir, const char *name, unsigned *v)
{
    unsigned x;
    char p[512], b[32];
    FILE *f;
    snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/%s", dir, name);
    if (!(f = fopen(p, "r")))
        return -1;
    if (!fgets(b, sizeof b, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    x = (unsigned)strtoul(b, NULL, 10);
    *v = x;
    return 0;
}

static int open_device(unsigned vid, unsigned pid, char *speed, size_t speed_len)
{
    DIR *d = opendir("/sys/bus/usb/devices");
    struct dirent *e;
    int fd = -1;

    if (!d)
        return -1;
    while ((e = readdir(d))) {
        unsigned v, p, bus, dev;
        char path[64], sp[512];
        if (read_hex(e->d_name, "idVendor", &v) || read_hex(e->d_name, "idProduct", &p) ||
            v != vid || p != pid)
            continue;
        if (read_dec(e->d_name, "busnum", &bus) || read_dec(e->d_name, "devnum", &dev))
            continue;
        snprintf(sp, sizeof sp, "/sys/bus/usb/devices/%s/speed", e->d_name);
        FILE *f = fopen(sp, "r");
        if (f) {
            if (!fgets(speed, (int)speed_len, f))
                speed[0] = 0;
            speed[strcspn(speed, "\n")] = 0;
            fclose(f);
        }
        snprintf(path, sizeof path, "/dev/bus/usb/%03u/%03u", bus, dev);
        fd = open(path, O_RDWR);
        if (fd < 0)
            fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        break;
    }
    closedir(d);
    return fd;
}

static int cmpd(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void report_latency(const char *name, double *s, int n)
{
    qsort(s, (size_t)n, sizeof *s, cmpd);
    printf("  %-30s p50 %7.1f us   p99 %7.1f us   max %8.1f us\n", name, s[n / 2], s[n * 99 / 100],
           s[n - 1]);
}

static void latency_control(int fd, int n)
{
    double *s = malloc(sizeof(double) * (size_t)n);
    unsigned char status[2];
    struct usbdevfs_ctrltransfer c = {
        .bRequestType = 0x80, .bRequest = 0 /* GET_STATUS */, .wLength = 2, .timeout = 1000, .data = status};
    for (int i = 0; i < n; i++) {
        double t = now_us();
        if (ioctl(fd, USBDEVFS_CONTROL, &c) < 0) {
            printf("  control transfer failed: %s\n", strerror(errno));
            free(s);
            return;
        }
        s[i] = now_us() - t;
    }
    report_latency("control GET_STATUS", s, n);
    free(s);
}

static void latency_bulk(int fd, unsigned ep, unsigned len, int n)
{
    double *s = malloc(sizeof(double) * (size_t)n);
    char *buf = malloc(len);
    char name[64];
    struct usbdevfs_bulktransfer b = {.ep = ep, .len = len, .timeout = 1000, .data = buf};
    for (int i = 0; i < n; i++) {
        double t = now_us();
        if (ioctl(fd, USBDEVFS_BULK, &b) < 0) {
            printf("  bulk transfer on ep 0x%02x failed: %s\n", ep, strerror(errno));
            free(s), free(buf);
            return;
        }
        s[i] = now_us() - t;
    }
    snprintf(name, sizeof name, "bulk %s %u B, one at a time", ep & 0x80 ? "IN" : "OUT", len);
    report_latency(name, s, n);
    free(s), free(buf);
}

/* Keep `depth` URBs in flight per direction for `secs` seconds. */
static void stream(int fd, unsigned ep, int do_in, int do_out, unsigned size, int depth, double secs)
{
    int total = (do_in + do_out) * depth;
    struct usbdevfs_urb *urbs = calloc((size_t)total, sizeof *urbs);
    unsigned long long bytes_in = 0, bytes_out = 0, n_in = 0, n_out = 0;
    double t0, t1;
    int i = 0, outstanding = 0, failed = 0;

    for (int d = 0; d < (do_in + do_out); d++) {
        int in = do_in && d == 0;
        for (int k = 0; k < depth; k++, i++) {
            urbs[i].type = USBDEVFS_URB_TYPE_BULK;
            urbs[i].endpoint = (unsigned char)(in ? (ep | 0x80) : (ep & 0x7F));
            urbs[i].buffer = malloc(size);
            urbs[i].buffer_length = (int)size;
            memset(urbs[i].buffer, 0x5A, size);
        }
    }
    t0 = now_us();
    for (i = 0; i < total; i++) {
        if (ioctl(fd, USBDEVFS_SUBMITURB, &urbs[i]) < 0) {
            printf("  submit failed: %s (raise /sys/module/usbcore/parameters/usbfs_memory_mb?)\n", strerror(errno));
            failed = 1;
            break;
        }
        outstanding++;
    }
    while (!failed && now_us() - t0 < secs * 1e6) {
        struct usbdevfs_urb *u;
        if (ioctl(fd, USBDEVFS_REAPURB, &u) < 0) {
            printf("  reap failed: %s\n", strerror(errno));
            failed = 1;
            break;
        }
        outstanding--;
        if (u->status) {
            printf("  URB failed: status %d\n", u->status);
            failed = 1;
            break;
        }
        if (u->endpoint & 0x80)
            bytes_in += (unsigned)u->actual_length, n_in++;
        else
            bytes_out += (unsigned)u->actual_length, n_out++;
        if (ioctl(fd, USBDEVFS_SUBMITURB, u) < 0) {
            printf("  resubmit failed: %s\n", strerror(errno));
            failed = 1;
            break;
        }
        outstanding++;
    }
    t1 = now_us();
    for (i = 0; i < total; i++)
        ioctl(fd, USBDEVFS_DISCARDURB, &urbs[i]);
    while (outstanding > 0) {
        struct usbdevfs_urb *u;
        if (ioctl(fd, USBDEVFS_REAPURB, &u) < 0)
            break;
        outstanding--;
    }
    if (!failed) {
        double sec = (t1 - t0) / 1e6;
        char name[64];
        snprintf(name, sizeof name, "%s %u KiB x%d", do_in && do_out ? "full duplex" : do_in ? "bulk IN" : "bulk OUT",
                 size / 1024, depth);
        printf("  %-30s", name);
        if (do_in)
            printf(" IN %7.1f MB/s (%6.0f URB/s)", bytes_in / sec / 1e6, n_in / sec);
        if (do_out)
            printf(" OUT %7.1f MB/s (%6.0f URB/s)", bytes_out / sec / 1e6, n_out / sec);
        printf("\n");
    }
    for (i = 0; i < total; i++)
        free(urbs[i].buffer);
    free(urbs);
}

int main(int argc, char **argv)
{
    unsigned vid = 0x1209, pid = 0x0001, ep = 1, size = 16384;
    int depth = 32, fd;
    unsigned iface = 0;
    double secs = 3;
    char speed[32] = "";

    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--dev"))
            sscanf(argv[i + 1], "%x:%x", &vid, &pid);
        else if (!strcmp(argv[i], "--ep"))
            ep = (unsigned)strtoul(argv[i + 1], NULL, 0);
        else if (!strcmp(argv[i], "--size"))
            size = (unsigned)strtoul(argv[i + 1], NULL, 0);
        else if (!strcmp(argv[i], "--depth"))
            depth = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--secs"))
            secs = atof(argv[i + 1]);
    }
    fd = open_device(vid, pid, speed, sizeof speed);
    if (fd < 0) {
        fprintf(stderr, "device %04x:%04x not found (attached? root?)\n", vid, pid);
        return 1;
    }
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        fprintf(stderr, "claim interface 0: %s\n", strerror(errno));
        return 1;
    }
    printf("device %04x:%04x (%s Mb/s), EP%u, %u-byte URBs, %d in flight per direction\n", vid, pid, speed,
           ep, size, depth);
    latency_control(fd, 5000);
    latency_bulk(fd, ep | 0x80, 512, 5000);
    latency_bulk(fd, ep & 0x7F, 512, 5000);
    stream(fd, ep, 1, 0, size, depth, secs);
    stream(fd, ep, 0, 1, size, depth, secs);
    stream(fd, ep, 1, 1, size, depth, secs);
    ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    close(fd);
    return 0;
}
