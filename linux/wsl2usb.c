/*
 * wsl2usb: links this WSL2 distribution with wsl2usb on Windows.
 *
 *   wsl2usb up [container...]  set this distribution up (sudo, once) and the named
 *                              running Docker containers, start wsl2usb on Windows
 *                              if needed, list the devices it offers
 *   wsl2usb list
 *   wsl2usb attach <busid>     (root) a device for a Linux driver, over USB/IP
 *   wsl2usb detach <port>      (root)
 *   wsl2usb status
 *   wsl2usb native <program>   run a libusb program on the system's libusb (for
 *                              devices attached over USB/IP)
 *   wsl2usb uninstall          (root) undo what `up` set up
 *   wsl2usb uninstall <container>...  undo it in those containers only
 *
 * `up` makes the fast path's libusb (linux/fastusb.c) the distribution's
 * libusb, so libusb programs reach the offered devices through shared memory,
 * and keeps a copy of the Windows program with a Start menu entry.
 *
 * attach hands a Hyper-V socket to the kernel's vhci_hcd, which speaks USB/IP
 * over it directly, so that data path never leaves the kernel here. It needs
 * the patched usbip-core from kernel/build-modules.sh (the stock usbip_recv()
 * uses MSG_WAITALL, which Hyper-V sockets reject above 16 KiB) and loads it
 * from build/kernel/out/<release>/ when no usbip-core is loaded.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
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
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../common/usbip_proto.h"

#define VHCI "/sys/devices/platform/vhci_hcd.0"
#define MARKER "/sys/module/usbip_core/parameters/wsl2usb_vsock"
#define STATE_DIR "/run/wsl2usb"
#define SHM_DIR "/mnt/wsl2usb-shm"                 /* linux/fastusb.c looks here */
#define LIB_DIR "/usr/local/lib/wsl2usb"           /* the fast path's libusb-1.0.so.0 */
#define LDCONF "/etc/ld.so.conf.d/00-wsl2usb.conf" /* sorts before the system's library directories */
#define BIN_LINK "/usr/local/bin/wsl2usb"
#define FSTAB "/etc/fstab"
#define FSTAB_NOTE "# wsl2usb: WSLg's shared memory for the fast path"
#define WIN_GUI "wsl2usb-gui.exe" /* kept in %LOCALAPPDATA%\Programs\wsl2usb */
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

static int agent_connect(int quiet)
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
        if (!quiet)
            fprintf(stderr, "cannot reach wsl2usb on Windows (vsock port %u): %s\n"
                            "start it with `wsl2usb up`\n",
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

/* Run argv[0] (searched in PATH) and return its exit status, -1 if it did not
 * run. With `out`, its standard output is captured (trimmed) and its errors
 * are discarded. */
static int run(char *const argv[], char *out, size_t n)
{
    int p[2], st;
    pid_t pid;

    if (out && pipe2(p, O_CLOEXEC))
        return -1;
    if ((pid = fork()) < 0) {
        if (out)
            close(p[0]), close(p[1]);
        return -1;
    }
    if (!pid) {
        int null = out ? open("/dev/null", O_WRONLY | O_CLOEXEC) : -1;
        if (out && (dup2(p[1], 1) < 0 || dup2(null, 2) < 0))
            _exit(127);
        execvp(argv[0], argv);
        _exit(127);
    }
    if (out) {
        size_t k = 0;
        ssize_t r;
        char rest[256];
        close(p[1]);
        while (k + 1 < n && (r = read(p[0], out + k, n - 1 - k)) > 0)
            k += (size_t)r;
        while (read(p[0], rest, sizeof rest) > 0) /* let it finish */
            ;
        close(p[0]);
        while (k && strchr("\r\n ", out[k - 1]))
            k--;
        out[k] = 0;
    }
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int read_all(const char *path, char **buf, size_t *len)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r = 0;

    *buf = NULL;
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) || !(*buf = malloc((size_t)st.st_size + 1))) {
        close(fd);
        return -1;
    }
    for (*len = 0; *len < (size_t)st.st_size && (r = read(fd, *buf + *len, (size_t)st.st_size - *len)) > 0;)
        *len += (size_t)r;
    close(fd);
    return r < 0 ? -1 : 0;
}

static int same_contents(const char *a, const char *b)
{
    char *x = NULL, *y = NULL;
    size_t n, m;
    int same = !read_all(a, &x, &n) && !read_all(b, &y, &m) && n == m && !memcmp(x, y, n);

    free(x);
    free(y);
    return same;
}

/* Write a new file and rename it over `path`, so readers see the old or the new one. */
static int write_new(const char *path, const char *buf, size_t len, mode_t mode)
{
    char tmp[PATH_MAX + 8];
    size_t done = 0;
    ssize_t r = 0;
    int fd, e;

    snprintf(tmp, sizeof tmp, "%s.new", path);
    if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode)) < 0)
        return -1;
    while (done < len && (r = write(fd, buf + done, len - done)) > 0)
        done += (size_t)r;
    if (r >= 0 && !fchmod(fd, mode) && !close(fd) && !rename(tmp, path))
        return 0;
    e = errno;
    if (r < 0)
        close(fd);
    unlink(tmp);
    errno = e;
    return -1;
}

static int copy_file(const char *from, const char *to, mode_t mode)
{
    char *buf;
    size_t len;
    int r = read_all(from, &buf, &len) ? -1 : write_new(to, buf, len, mode);

    free(buf);
    return r;
}

/* This program, following symlinks such as BIN_LINK: linux/wsl2usb in the tree it was built in. */
static int self_path(char out[PATH_MAX])
{
    if (realpath("/proc/self/exe", out))
        return 0;
    perror("/proc/self/exe");
    return -1;
}

static void beside(const char *self, const char *rel, char *out, size_t n) /* a path relative to linux/ */
{
    snprintf(out, n, "%.*s/%s", (int)(strrchr(self, '/') - self), self, rel);
}

/* Load the patched usbip-core and vhci-hcd that `make modules` built for the running kernel. */
static int load_modules(void)
{
    static const char *const mods[] = {"usbip-core.ko", "vhci-hcd.ko"};
    char *modprobe[] = {"modprobe", "-q", "usbcore", NULL};
    char self[PATH_MAX], rel[128], path[PATH_MAX];
    struct utsname u;

    if (uname(&u) || self_path(self))
        return -1;
    run(modprobe, NULL, 0); /* vhci-hcd needs it; some kernels have it built in */
    for (size_t i = 0; i < sizeof mods / sizeof *mods; i++) {
        int fd;
        snprintf(rel, sizeof rel, "../build/kernel/out/%s/%s", u.release, mods[i]);
        beside(self, rel, path, sizeof path);
        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
            fprintf(stderr, "%s: %s (build it with `make modules`)\n", path, strerror(errno));
            return -1;
        }
        if (syscall(SYS_finit_module, fd, "", 0) && errno != EEXIST) {
            fprintf(stderr, "loading %s failed: %s\n", path, strerror(errno));
            close(fd);
            return -1;
        }
        close(fd);
    }
    return 0;
}

static int cmd_list(uint32_t *count)
{
    struct op_common req = {htons(USBIP_VERSION), htons(OP_REQ_DEVLIST), 0}, rep;
    uint32_t n;
    int fd = agent_connect(0);

    if (fd < 0)
        return 1;
    if (write_exact(fd, &req, sizeof req) || read_exact(fd, &rep, sizeof rep) ||
        ntohs(rep.code) != OP_REP_DEVLIST || read_exact(fd, &n, sizeof n)) {
        fprintf(stderr, "device list request failed\n");
        close(fd);
        return 1;
    }
    n = ntohl(n);
    if (count)
        *count = n;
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
    if (mfd < 0 && !load_modules())
        mfd = open(MARKER, O_RDONLY);
    if (mfd < 0 || read(mfd, marker, sizeof marker - 1) <= 0 || marker[0] != '1') {
        fprintf(stderr, "the patched usbip-core is not loaded (%s missing).\n"
                        "If another usbip-core is loaded (usbipd-win loads one), unload it first:\n"
                        "  sudo rmmod vhci_hcd usbip_core\n",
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

    fd = agent_connect(0);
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

/* ---- up / uninstall -------------------------------------------------------------------- */

static int share_mounted(void)
{
    char line[512], dev[64], dir[256], type[64];
    FILE *f = fopen("/proc/mounts", "r");
    int mounted = 0;

    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %255s %63s", dev, dir, type) == 3 && !strcmp(dir, SHM_DIR) && !strcmp(type, "virtiofs"))
            mounted = 1;
    if (f)
        fclose(f);
    return mounted;
}

static int in_fstab(const char *line) /* an entry for SHM_DIR, or our note */
{
    char dev[64], dir[256];
    return !strncmp(line, FSTAB_NOTE, strlen(FSTAB_NOTE)) ||
           (sscanf(line, "%63s %255s", dev, dir) == 2 && dev[0] != '#' && !strcmp(dir, SHM_DIR));
}

static int fstab_has_share(void)
{
    char line[512];
    FILE *f = fopen(FSTAB, "r");
    int found = 0;

    while (f && fgets(line, sizeof line, f))
        found |= in_fstab(line) && line[0] != '#';
    if (f)
        fclose(f);
    return found;
}

static int bin_link_ok(const char *self) /* BIN_LINK runs this program, or is someone else's file */
{
    char target[PATH_MAX];
    struct stat st;
    ssize_t n;

    if (lstat(BIN_LINK, &st))
        return 0;
    if (!S_ISLNK(st.st_mode))
        return 1;
    n = readlink(BIN_LINK, target, sizeof target - 1);
    target[n > 0 ? n : 0] = 0;
    return !strcmp(target, self);
}

static int system_ready(const char *self, const char *lib)
{
    return same_contents(lib, LIB_DIR "/libusb-1.0.so.0") && !access(LDCONF, F_OK) && bin_link_ok(self) &&
           fstab_has_share() && share_mounted();
}

/* Make the fast path this distribution's libusb, put wsl2usb on PATH, and
 * mount WSLg's shared memory now and at every start. Root; idempotent. */
static int system_install(const char *self, const char *lib)
{
    static const char conf[] = "# wsl2usb: libusb programs use the fast path "
                               "(`wsl2usb uninstall [container]` in WSL removes this)\n" LIB_DIR "\n";
    char *ldconfig[] = {"ldconfig", NULL};
    char *old;
    size_t len;
    FILE *f;

    if (!same_contents(lib, LIB_DIR "/libusb-1.0.so.0") || access(LDCONF, F_OK)) {
        if ((mkdir(LIB_DIR, 0755) && errno != EEXIST) || copy_file(lib, LIB_DIR "/libusb-1.0.so.0", 0644) ||
            write_new(LDCONF, conf, sizeof conf - 1, 0644)) {
            fprintf(stderr, "cannot install the fast path in %s: %s\n", LIB_DIR, strerror(errno));
            return -1;
        }
        if (run(ldconfig, NULL, 0)) {
            fprintf(stderr, "ldconfig failed\n");
            return -1;
        }
        printf("libusb programs in this distribution now use the fast path (%s)\n", LIB_DIR);
    }
    if (!bin_link_ok(self)) {
        unlink(BIN_LINK); /* a link to another build */
        if (symlink(self, BIN_LINK))
            fprintf(stderr, "cannot link %s: %s\n", BIN_LINK, strerror(errno));
        else
            printf("%s runs %s\n", BIN_LINK, self);
    }
    if (!fstab_has_share()) {
        int newline = read_all(FSTAB, &old, &len) || !len || old[len - 1] == '\n', bad;
        free(old);
        if ((f = fopen(FSTAB, "a"))) {
            bad = fprintf(f, "%s" FSTAB_NOTE "\nwslg " SHM_DIR " virtiofs dax=always,nofail 0 0\n",
                          newline ? "" : "\n") < 0;
            bad |= fclose(f) != 0;
        }
        if (!f || bad) {
            fprintf(stderr, "cannot add the shared memory to %s: %s\n", FSTAB, strerror(errno));
            return -1;
        }
        printf("%s mounts WSLg's shared memory at %s at every start\n", FSTAB, SHM_DIR);
    }
    if (!share_mounted()) {
        if ((mkdir(SHM_DIR, 0755) && errno != EEXIST) || mount("wslg", SHM_DIR, "virtiofs", 0, "dax=always")) {
            fprintf(stderr, "cannot mount WSLg's shared memory at %s: %s\n"
                            "it exists while GUI apps are enabled in WSL (guiApplications, on by default)\n",
                    SHM_DIR, strerror(errno));
            return -1;
        }
        printf("WSLg's shared memory is mounted at %s\n", SHM_DIR);
    }
    return 0;
}

static int removed(const char *path, int dir) /* 0 once it is gone */
{
    if (!(dir ? rmdir(path) : unlink(path)) || errno == ENOENT)
        return 0;
    fprintf(stderr, "cannot remove %s: %s\n", path, strerror(errno));
    return -1;
}

static int system_uninstall(void)
{
    char *ldconfig[] = {"ldconfig", NULL}, line[512], *tmp = FSTAB ".wsl2usb";
    FILE *in, *out;
    struct stat st;
    int r = removed(LIB_DIR "/libusb-1.0.so.0", 0);

    r |= removed(LIB_DIR, 1); /* after the file in it */
    r |= removed(LDCONF, 0);
    if (run(ldconfig, NULL, 0))
        fprintf(stderr, "ldconfig failed\n"), r = -1;
    if (!lstat(BIN_LINK, &st) && S_ISLNK(st.st_mode))
        r |= removed(BIN_LINK, 0);
    if ((in = fopen(FSTAB, "r"))) {
        if (!(out = fopen(tmp, "w"))) {
            fclose(in);
            fprintf(stderr, "cannot rewrite %s: %s\n", FSTAB, strerror(errno));
            return -1;
        }
        while (fgets(line, sizeof line, in))
            if (!in_fstab(line))
                fputs(line, out);
        fclose(in);
        if (fclose(out) || rename(tmp, FSTAB)) {
            fprintf(stderr, "cannot rewrite %s: %s\n", FSTAB, strerror(errno));
            unlink(tmp);
            r = -1;
        }
    }
    if (share_mounted() && umount2(SHM_DIR, MNT_DETACH))
        fprintf(stderr, "cannot unmount %s: %s\n", SHM_DIR, strerror(errno)), r = -1;
    return r | removed(SHM_DIR, 1);
}

/* ---- Docker containers ----------------------------------------------------------------- */

/* A container has its own libusb and file system. `up NAME` mounts WSLg's
 * share in a running container (until it stops), then copies in the
 * distribution's root-owned copies of the library and the loader
 * configuration, at the same paths. It takes a privileged container: mounting
 * needs CAP_SYS_ADMIN, and Docker's default seccomp profile refuses Hyper-V
 * sockets. */
static int containers_ok(char **names)
{
    for (; *names; names++) {
        const char *c = *names;
        int ok = isalnum((unsigned char)*c);
        while (ok && *++c)
            ok = isalnum((unsigned char)*c) || strchr("_.-", *c);
        if (!ok) { /* Docker's rule for container names; IDs follow it too */
            fprintf(stderr, "not a Docker container name: %s\n", *names);
            return 0;
        }
    }
    return 1;
}

static int in_container(const char *name, char *const cmd[]) /* cmd's exit status, run as root in it */
{
    char *argv[16] = {"docker", "exec", "-u", "root", (char *)name};
    int n = 5;

    while (*cmd && n < 15)
        argv[n++] = *cmd++;
    argv[n] = NULL;
    return run(argv, NULL, 0);
}

static int copy_into(const char *name, const char *path) /* to the same path in the container */
{
    char to[PATH_MAX];
    char *cp[] = {"docker", "cp", (char *)path, to, NULL};

    if (snprintf(to, sizeof to, "%s:%s", name, path) >= (int)sizeof to)
        return -1;
    return run(cp, NULL, 0);
}

static int container_has_share(const char *name)
{
    char *grep[] = {"grep", "-q", " " SHM_DIR " virtiofs ", "/proc/mounts", NULL};
    return !in_container(name, grep);
}

static int container_install(const char *name)
{
    char *dirs[] = {"mkdir", "-p", LIB_DIR, SHM_DIR, NULL};
    char *mount_share[] = {"mount", "-t", "virtiofs", "-o", "dax=always", "wslg", SHM_DIR, NULL};
    char *own[] = {"chown", "0:0", LIB_DIR "/libusb-1.0.so.0", LDCONF, NULL}; /* docker cp keeps our owner */
    char *ldconfig[] = {"ldconfig", NULL};

    if (in_container(name, dirs) || (!container_has_share(name) && in_container(name, mount_share))) {
        fprintf(stderr, "cannot mount WSLg's shared memory in container %s: is it running, with --privileged?\n", name);
        return -1;
    }
    if (copy_into(name, LIB_DIR "/libusb-1.0.so.0") || copy_into(name, LDCONF) || in_container(name, own) ||
        in_container(name, ldconfig)) {
        fprintf(stderr, "cannot install the fast path in container %s\n", name);
        return -1;
    }
    printf("libusb programs in container %s now use the fast path; after it restarts, run `wsl2usb up %s` again\n",
           name, name);
    return 0;
}

static int container_uninstall(const char *name)
{
    char *unmount[] = {"umount", "-l", SHM_DIR, NULL};
    char *rm[] = {"rm", "-df", LIB_DIR "/libusb-1.0.so.0", LDCONF, LIB_DIR, SHM_DIR, NULL};
    char *ldconfig[] = {"ldconfig", NULL};
    int r = container_has_share(name) && in_container(name, unmount);

    r |= in_container(name, rm) != 0;
    r |= in_container(name, ldconfig) != 0; /* also after a partial rm: the loader cache must not name a gone file */
    if (r) {
        fprintf(stderr, "cannot undo everything `wsl2usb up %s` did there (see above)\n", name);
        return -1;
    }
    printf("libusb programs in container %s use its own libusb again\n", name);
    return 0;
}

/* Starting Windows programs needs WSL's interop socket, which sudo's clean environment does not name. */
static void find_interop(void)
{
    if (!getenv("WSL_INTEROP") && !access("/run/WSL/1_interop", F_OK))
        setenv("WSL_INTEROP", "/run/WSL/1_interop", 1);
}

static int windows_program(const char *in_system32, char *out, size_t n) /* its path here */
{
    char win[PATH_MAX];
    char *conv[] = {"wslpath", "-u", win, NULL};

    snprintf(win, sizeof win, "C:\\Windows\\System32\\%s", in_system32);
    return run(conv, out, n) || !out[0] ? -1 : 0;
}

/* %LOCALAPPDATA%\Programs\wsl2usb, as a path here; created. */
static int windows_dir(char *out, size_t n)
{
    char cmd[PATH_MAX], win[PATH_MAX], local[PATH_MAX], *slash;
    char *echo[] = {cmd, "/d", "/c", "echo %LOCALAPPDATA%", NULL}, *conv[] = {"wslpath", "-u", win, NULL};

    if (windows_program("cmd.exe", cmd, sizeof cmd) || run(echo, win, sizeof win) || !win[0] || win[0] == '%' ||
        run(conv, local, sizeof local) || !local[0]) {
        fprintf(stderr, "cannot find %%LOCALAPPDATA%% on Windows\n");
        return -1;
    }
    if (snprintf(out, n, "%s/Programs/wsl2usb", local) >= (int)n)
        return -1;
    slash = strrchr(out, '/');
    *slash = 0;
    mkdir(out, 0755); /* %LOCALAPPDATA%\Programs first */
    *slash = '/';
    if (mkdir(out, 0755) && errno != EEXIST) {
        fprintf(stderr, "cannot create %s: %s\n", out, strerror(errno));
        return -1;
    }
    return 0;
}

/* Run a PowerShell command on Windows with W2U_EXE = `exe` as a Windows path. */
static int powershell(const char *command, const char *exe)
{
    char ps[PATH_MAX], win[PATH_MAX], wslenv[1024];
    char *conv[] = {"wslpath", "-w", (char *)exe, NULL};
    char *argv[] = {ps, "-NoProfile", "-NonInteractive", "-Command", (char *)command, NULL};
    const char *old = getenv("WSLENV");

    if (windows_program("WindowsPowerShell\\v1.0\\powershell.exe", ps, sizeof ps) || run(conv, win, sizeof win))
        return -1;
    snprintf(wslenv, sizeof wslenv, "%s%sW2U_EXE", old ? old : "", old && *old ? ":" : "");
    setenv("W2U_EXE", win, 1);
    setenv("WSLENV", wslenv, 1); /* passes W2U_EXE to Windows */
    return run(argv, NULL, 0);
}

#define START_MENU_LINK "([Environment]::GetFolderPath('Programs') + '\\wsl2usb.lnk')"

/* Keep a copy of the Windows program in %LOCALAPPDATA%\Programs\wsl2usb with
 * a Start menu entry, so that it starts from Windows too. `exe` becomes the
 * program to start: that copy, or the build in this tree without one. */
static void windows_install(const char *gui, char *exe, size_t n)
{
    char dir[PATH_MAX], copy[PATH_MAX + 32];
    int fresh;

    snprintf(exe, n, "%s", gui);
    if (windows_dir(dir, sizeof dir))
        return;
    snprintf(copy, sizeof copy, "%s/" WIN_GUI, dir);
    fresh = access(copy, F_OK) != 0;
    if (!same_contents(gui, copy) && copy_file(gui, copy, 0755)) {
        if (fresh) {
            fprintf(stderr, "cannot copy wsl2usb to %s: %s\n", copy, strerror(errno));
            return;
        }
        printf("The wsl2usb running on Windows is older than this build: close it and run `wsl2usb up` again.\n");
    }
    snprintf(exe, n, "%s", copy);
    if (fresh && !powershell("$l = (New-Object -ComObject WScript.Shell).CreateShortcut(" START_MENU_LINK
                             "); $l.TargetPath = $env:W2U_EXE; $l.Description = 'USB devices for WSL'; $l.Save()",
                             copy))
        printf("wsl2usb is in the Windows Start menu\n");
}

static int agent_answers(void)
{
    int fd = agent_connect(1);
    if (fd < 0)
        return 0;
    close(fd);
    return 1;
}

static int as_root(char **argv) /* run this command again through sudo */
{
    char self[PATH_MAX], **args;
    int n = 0;

    while (argv[n])
        n++;
    if (self_path(self) || !(args = calloc((size_t)n + 2, sizeof *args)))
        return 1;
    args[0] = "sudo";
    args[1] = self;
    for (int i = 1; i < n; i++)
        args[i + 1] = argv[i];
    fflush(stdout);
    execvp("sudo", args);
    perror("sudo");
    return 1;
}

static int cmd_up(char **argv, char **containers)
{
    char self[PATH_MAX], lib[PATH_MAX], gui[PATH_MAX], exe[PATH_MAX + 32];
    char *start[] = {exe, NULL};
    uint32_t count = 0;
    int tries = 0, st;

    if (!containers_ok(containers) || self_path(self))
        return 1;
    beside(self, "fastpath/libusb-1.0.so.0", lib, sizeof lib);
    beside(self, "../agent/" WIN_GUI, gui, sizeof gui);
    if (access(lib, R_OK) || access(gui, R_OK)) {
        fprintf(stderr, "%s or %s is missing: build wsl2usb first (make)\n", lib, gui);
        return 1;
    }
    if (!system_ready(self, lib)) {
        if (geteuid())
            return as_root(argv);
        if (system_install(self, lib))
            return 1;
    }
    for (; *containers; containers++)
        if (container_install(*containers))
            return 1;
    find_interop();
    windows_install(gui, exe, sizeof exe);
    if (!agent_answers()) {
        printf("Starting wsl2usb on Windows: approve its administrator prompt there.\n");
        fflush(stdout);
        if ((st = run(start, NULL, 0))) {
            fprintf(stderr, st == 127 ? "cannot start Windows programs from WSL (interop disabled?)\n"
                                      : "wsl2usb did not start on Windows (administrator prompt declined?)\n");
            return 1;
        }
        while (!agent_answers()) /* it finds this VM within seconds; each try waits up to 2 s */
            if (++tries == 15) {
                fprintf(stderr, "wsl2usb runs on Windows but does not answer: see its window\n");
                return 1;
            }
    }
    printf("Connected to wsl2usb on Windows. Devices offered to WSL:\n");
    if (cmd_list(&count))
        return 1;
    if (!count)
        printf("None yet: tick devices in the wsl2usb window on Windows.\n");
    else
        printf("libusb programs (UHD, ...) use them directly; for a Linux driver: sudo wsl2usb attach <busid>\n");
    return 0;
}

static int cmd_uninstall(char **argv, char **containers)
{
    char dir[PATH_MAX], copy[PATH_MAX + 32];
    int on_windows, r = 0;

    if (*containers) { /* only them */
        if (!containers_ok(containers))
            return 1;
        for (; *containers; containers++)
            r |= container_uninstall(*containers);
        return r ? 1 : 0;
    }
    if (geteuid())
        return as_root(argv);
    find_interop();
    if ((on_windows = !windows_dir(dir, sizeof dir))) {
        snprintf(copy, sizeof copy, "%s/" WIN_GUI, dir);
        if (unlink(copy) && errno != ENOENT) {
            fprintf(stderr, "cannot remove %s (%s): close wsl2usb on Windows first\n", copy, strerror(errno));
            return 1;
        }
        removed(dir, 1);
        if (powershell("Remove-Item -LiteralPath " START_MENU_LINK " -ErrorAction SilentlyContinue", copy))
            fprintf(stderr, "cannot remove the Start menu entry wsl2usb\n");
    }
    if (system_uninstall())
        return 1;
    printf("wsl2usb is uninstalled: libusb programs use the system's libusb again\n");
    if (on_windows)
        return 0;
    printf("Remove %%LOCALAPPDATA%%\\Programs\\wsl2usb and the Start menu entry wsl2usb on Windows yourself.\n");
    return 1;
}

/* Run a program on the system's own libusb instead of the fast path, for a device attached over USB/IP. */
static int cmd_native(char **argv)
{
    static const char *const libs[] = {"/lib/x86_64-linux-gnu/libusb-1.0.so.0",
                                       "/usr/lib/x86_64-linux-gnu/libusb-1.0.so.0", "/usr/lib64/libusb-1.0.so.0",
                                       "/usr/lib/libusb-1.0.so.0"};
    const char *old = getenv("LD_PRELOAD");
    char preload[PATH_MAX * 2];

    for (size_t i = 0; i < sizeof libs / sizeof *libs; i++) {
        if (access(libs[i], R_OK))
            continue;
        snprintf(preload, sizeof preload, "%s%s%s", libs[i], old && *old ? " " : "", old ? old : "");
        setenv("LD_PRELOAD", preload, 1); /* loaded first, it is the libusb-1.0.so.0 the program gets */
        execvp(argv[0], argv);
        perror(argv[0]);
        return 127;
    }
    fprintf(stderr, "the system's libusb is not installed (libusb-1.0-0)\n");
    return 1;
}

int main(int argc, char **argv)
{
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "--port")) {
        g_port = (unsigned)strtoul(argv[i + 1], NULL, 0);
        i += 2;
    }
    if (i < argc && !strcmp(argv[i], "up"))
        return cmd_up(argv, argv + i + 1);
    if (i < argc && !strcmp(argv[i], "list"))
        return cmd_list(NULL);
    if (i + 1 < argc && !strcmp(argv[i], "attach"))
        return cmd_attach(argv[i + 1]);
    if (i + 1 < argc && !strcmp(argv[i], "detach"))
        return cmd_detach(argv[i + 1]);
    if (i < argc && !strcmp(argv[i], "status"))
        return cmd_status();
    if (i + 1 < argc && !strcmp(argv[i], "native"))
        return cmd_native(argv + i + 1);
    if (i < argc && !strcmp(argv[i], "uninstall"))
        return cmd_uninstall(argv, argv + i + 1);
    fprintf(stderr, "usage: wsl2usb [--port N] up [container...] | list | attach <busid> | detach <port> | status |\n"
                    "               native <program> [args...] | uninstall [container...]\n");
    return 2;
}
