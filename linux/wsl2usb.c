/*
 * wsl2usb: attach USB devices exported by the Windows agent (wsl2usb-agent.exe)
 * to this WSL2 instance. The kernel's vhci_hcd speaks USB/IP directly over the
 * Hyper-V socket we hand it, so the data path never leaves the kernel here.
 *
 *   wsl2usb list
 *   wsl2usb attach <busid>     (root)
 *   wsl2usb detach <port>      (root)
 *   wsl2usb status
 *   wsl2usb fastpath           (root) mount WSLg's shared memory for the fast path
 *
 * Requires the patched usbip-core from kernel/build-modules.sh: the stock
 * usbip_recv() uses MSG_WAITALL, which Hyper-V sockets reject above 16 KiB.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../common/usbip_proto.h"

#define VHCI "/sys/devices/platform/vhci_hcd.0"
#define MARKER "/sys/module/usbip_core/parameters/wsl2usb_vsock"
#define STATE_DIR "/run/wsl2usb"
#define SHM_DIR "/mnt/wsl2usb-shm" /* linux/fastusb.c looks here */
#define VDEV_ST_NULL 4

static unsigned g_port = WSL2USB_VSOCK_PORT;

static int read_exact(int fd, void *p, size_t n)
{
    char *c = p;
    while (n) {
        ssize_t k = recv(fd, c, n, 0);
        if (k <= 0)
            return -1;
        c += k;
        n -= (size_t)k;
    }
    return 0;
}

static int write_exact(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t k = send(fd, c, n, MSG_NOSIGNAL);
        if (k <= 0)
            return -1;
        c += k;
        n -= (size_t)k;
    }
    return 0;
}

static int agent_connect(void)
{
    struct sockaddr_vm a = {.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = g_port};
    int buf = 128 * 1024; /* the kernel doubles it: 256 KiB VMBus rings, the hv_sock maximum */
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);

    if (fd < 0) {
        perror("socket(AF_VSOCK)");
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) {
        fprintf(stderr, "cannot reach wsl2usb-agent on vsock port %u: %s\n"
                        "is wsl2usb-agent.exe running for this VM (--vmid $(wslinfo --vm-id))?\n",
                g_port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static const char *speed_name(unsigned s)
{
    switch (s) {
    case USBIP_SPEED_LOW: return "low";
    case USBIP_SPEED_FULL: return "full";
    case USBIP_SPEED_HIGH: return "high";
    case USBIP_SPEED_SUPER: return "super";
    default: return "?";
    }
}

static int write_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    ssize_t n;
    if (fd < 0)
        return -1;
    n = write(fd, s, strlen(s));
    if (n < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    close(fd);
    return 0;
}

static int cmd_list(void)
{
    struct op_common req = {htons(USBIP_VERSION), htons(OP_REQ_DEVLIST), 0}, rep;
    uint32_t n;
    int fd = agent_connect();

    if (fd < 0)
        return 1;
    if (write_exact(fd, &req, sizeof req) || read_exact(fd, &rep, sizeof rep) ||
        ntohs(rep.code) != OP_REP_DEVLIST || read_exact(fd, &n, sizeof n)) {
        fprintf(stderr, "device list request failed\n");
        close(fd);
        return 1;
    }
    n = ntohl(n);
    printf("%-12s %-9s %-6s %s\n", "BUSID", "VID:PID", "SPEED", "PATH");
    for (uint32_t i = 0; i < n; i++) {
        struct usbip_usb_device d;
        struct usbip_usb_interface ifc;
        if (read_exact(fd, &d, sizeof d))
            break;
        for (unsigned j = 0; j < d.bNumInterfaces; j++)
            if (read_exact(fd, &ifc, sizeof ifc))
                break;
        d.busid[sizeof d.busid - 1] = d.path[sizeof d.path - 1] = 0;
        printf("%-12s %04x:%04x %-6s %s\n", d.busid, ntohs(d.idVendor), ntohs(d.idProduct),
               speed_name(ntohl(d.speed)), d.path);
    }
    close(fd);
    return 0;
}

/* First free vhci port on the hub matching the device speed. */
static int free_port(unsigned speed, int skip)
{
    char line[256], hub[8];
    unsigned port, sta;
    int want_ss = speed == USBIP_SPEED_SUPER, found = -1;
    FILE *f = fopen(VHCI "/status", "r");

    if (!f)
        return -1;
    if (!fgets(line, sizeof line, f)) { /* header */
        fclose(f);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%7s %u %u", hub, &port, &sta) != 3)
            continue;
        if ((!strcmp(hub, "ss")) == want_ss && sta == VDEV_ST_NULL && (int)port > skip) {
            found = (int)port;
            break;
        }
    }
    fclose(f);
    return found;
}

static int cmd_attach(const char *busid)
{
    struct op_common req = {htons(USBIP_VERSION), htons(OP_REQ_IMPORT), 0}, rep;
    struct usbip_usb_device d;
    char bid[32] = {0}, buf[128], marker[8] = {0};
    unsigned speed, devid;
    int fd, port = -1, mfd;

    if (geteuid() != 0) {
        fprintf(stderr, "attach needs root (sudo)\n");
        return 1;
    }
    mfd = open(MARKER, O_RDONLY);
    if (mfd < 0 || read(mfd, marker, sizeof marker - 1) <= 0 || marker[0] != '1') {
        fprintf(stderr, "patched usbip-core is not loaded (%s missing).\n"
                        "Build and load it: kernel/build-modules.sh, then insmod usbip-core.ko and vhci-hcd.ko\n",
                MARKER);
        if (mfd >= 0)
            close(mfd);
        return 1;
    }
    close(mfd);
    if (access(VHCI "/attach", W_OK)) {
        fprintf(stderr, "vhci_hcd is not loaded\n");
        return 1;
    }

    fd = agent_connect();
    if (fd < 0)
        return 1;
    snprintf(bid, sizeof bid, "%s", busid);
    if (write_exact(fd, &req, sizeof req) || write_exact(fd, bid, sizeof bid) ||
        read_exact(fd, &rep, sizeof rep)) {
        fprintf(stderr, "import request failed\n");
        close(fd);
        return 1;
    }
    if (ntohs(rep.code) != OP_REP_IMPORT || rep.status != 0) {
        fprintf(stderr, "agent refused %s (unknown busid or already attached)\n", busid);
        close(fd);
        return 1;
    }
    if (read_exact(fd, &d, sizeof d)) {
        fprintf(stderr, "short import reply\n");
        close(fd);
        return 1;
    }
    speed = ntohl(d.speed);
    devid = ntohl(d.busnum) << 16 | (ntohl(d.devnum) & 0xFFFF);

    /* Hand the connected socket to vhci_hcd; retry if another attach races us for a port. */
    for (;;) {
        port = free_port(speed, port);
        if (port < 0) {
            fprintf(stderr, "no free %s vhci port\n", speed == USBIP_SPEED_SUPER ? "SuperSpeed" : "high-speed");
            close(fd);
            return 1;
        }
        snprintf(buf, sizeof buf, "%d %d %u %u", port, fd, devid, speed);
        if (write_file(VHCI "/attach", buf) == 0)
            break;
        if (errno != EBUSY) {
            fprintf(stderr, "vhci attach failed: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
    }
    close(fd); /* vhci_hcd holds its own reference to the socket */

    mkdir(STATE_DIR, 0755);
    snprintf(buf, sizeof buf, STATE_DIR "/port%d", port);
    {
        FILE *f = fopen(buf, "w");
        if (f) {
            fprintf(f, "%s %04x:%04x\n", busid, ntohs(d.idVendor), ntohs(d.idProduct));
            fclose(f);
        }
    }
    printf("attached %s (%04x:%04x, %s speed) on vhci port %d\n", busid, ntohs(d.idVendor),
           ntohs(d.idProduct), speed_name(speed), port);
    return 0;
}

static int cmd_detach(const char *port)
{
    char path[64];
    if (geteuid() != 0) {
        fprintf(stderr, "detach needs root (sudo)\n");
        return 1;
    }
    if (write_file(VHCI "/detach", port)) {
        fprintf(stderr, "detach port %s failed: %s\n", port, strerror(errno));
        return 1;
    }
    snprintf(path, sizeof path, STATE_DIR "/port%s", port);
    unlink(path);
    printf("detached port %s\n", port);
    return 0;
}

static int cmd_status(void)
{
    char line[256], hub[8], path[64], what[96];
    unsigned port, sta, spd;
    FILE *f = fopen(VHCI "/status", "r");
    int any = 0;

    if (!f) {
        fprintf(stderr, "vhci_hcd is not loaded\n");
        return 1;
    }
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        return 1;
    }
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "%7s %u %u %u", hub, &port, &sta, &spd) != 4 || sta == VDEV_ST_NULL)
            continue;
        snprintf(path, sizeof path, STATE_DIR "/port%u", port);
        FILE *s = fopen(path, "r");
        what[0] = 0;
        if (s) {
            if (!fgets(what, sizeof what, s))
                what[0] = 0;
            what[strcspn(what, "\n")] = 0;
            fclose(s);
        }
        printf("port %-2u %s  %s\n", port, hub, what[0] ? what : "(unknown)");
        any = 1;
    }
    fclose(f);
    if (!any)
        printf("no devices attached\n");
    return 0;
}

/* Mount WSLg's shared-memory share where the fast path's libusb (fastusb.c) expects it. */
static int cmd_fastpath(void)
{
    char line[512], exe[PATH_MAX], *slash;
    int mounted = 0;
    ssize_t n;
    FILE *f;

    if (geteuid() != 0) {
        fprintf(stderr, "fastpath needs root (sudo)\n");
        return 1;
    }
    if ((f = fopen("/proc/mounts", "r"))) {
        while (fgets(line, sizeof line, f)) {
            char dev[64], dir[256], type[64];
            if (sscanf(line, "%63s %255s %63s", dev, dir, type) == 3 && !strcmp(dir, SHM_DIR) &&
                !strcmp(type, "virtiofs"))
                mounted = 1;
        }
        fclose(f);
    }
    if (!mounted && ((mkdir(SHM_DIR, 0755) && errno != EEXIST) || mount("wslg", SHM_DIR, "virtiofs", 0, "dax=always"))) {
        fprintf(stderr, "cannot mount WSLg's shared memory at %s: %s\n"
                        "it exists while GUI apps are enabled in WSL (guiApplications, on by default)\n",
                SHM_DIR, strerror(errno));
        return 1;
    }
    n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    if ((slash = strrchr(exe, '/')))
        *slash = 0;
    printf("WSLg's shared memory is mounted at %s. Run libusb programs on the fast path with\n"
           "  LD_LIBRARY_PATH=%s/fastpath <program>\n",
           SHM_DIR, exe);
    return 0;
}

int main(int argc, char **argv)
{
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "--port")) {
        g_port = (unsigned)strtoul(argv[i + 1], NULL, 0);
        i += 2;
    }
    if (i < argc && !strcmp(argv[i], "list"))
        return cmd_list();
    if (i + 1 < argc && !strcmp(argv[i], "attach"))
        return cmd_attach(argv[i + 1]);
    if (i + 1 < argc && !strcmp(argv[i], "detach"))
        return cmd_detach(argv[i + 1]);
    if (i < argc && !strcmp(argv[i], "status"))
        return cmd_status();
    if (i < argc && !strcmp(argv[i], "fastpath"))
        return cmd_fastpath();
    fprintf(stderr, "usage: wsl2usb [--port N] list | attach <busid> | detach <port> | status | fastpath\n");
    return 2;
}
