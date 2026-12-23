/*
 * fastusb: a drop-in libusb-1.0.so.0 for WSL that runs libusb calls on the
 * Windows agent through shared memory (the wsl2usb fast path, see
 * common/fastpath_proto.h) instead of through usbfs and USB/IP. `wsl2usb up`
 * installs it as the distribution's libusb, so every libusb program uses it;
 * a build in this tree also works on its own:
 *
 *   LD_LIBRARY_PATH=<repo>/linux/fastpath uhd_usrp_probe --args type=b200
 *
 * It exports every function of the libusb it is built against (linux/Makefile
 * checks), so any libusb program loads. Devices, their device and
 * configuration descriptors, and control, bulk and interrupt transfers work.
 * Isochronous and bulk-stream transfers, hotplug, poll-fd integration, BOS
 * descriptors and alternate settings other than 0 are not available; those
 * calls fail the way libusb does where a platform lacks them.
 *
 * The library connects to the agent at the first device list, not in
 * libusb_init(): loading it costs nothing, and a program that started before
 * the agent finds it on a later list. Without the agent there are no devices.
 *
 * Events work like libusb's: one thread at a time handles them, takes
 * completions from the shared ring and runs the transfer callbacks; a
 * synchronous call handles events itself when no other thread does. The
 * handling thread polls while completions keep coming and otherwise sleeps on
 * the agent connection, where the agent writes a byte to wake it.
 */
#define _GNU_SOURCE
#include <libusb-1.0/libusb.h>

#include "../common/fastpath_proto.h"
#include "../common/usbip_proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/vm_sockets.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#define SHM_DIR "/mnt/wsl2usb-shm" /* where `wsl2usb up` mounts WSLg's share; WSL2USB_SHM_DIR overrides */
#define CLS_MIN 10                 /* arena blocks are 1 KiB ... */
#define CLS_MAX 25                 /* ... to 32 MiB (FP_MAX_TRANSFER) */
#define WAIT_SLICE_NS 10000000ull  /* a synchronous call handles events in 10 ms slices */
#define POST_WAIT_NS 5000000000ull /* longest wait for room in the request ring */
#define RETRY_NS 5000000000ull     /* fewest nanoseconds between attempts to reach the agent */
#define CONNECT_TIMEOUT_MS 500     /* the agent answers a connection in about a millisecond */

_Static_assert((int)FP_ST_OVERFLOW == (int)LIBUSB_TRANSFER_OVERFLOW &&
                   (int)FP_ST_NO_DEVICE == (int)LIBUSB_TRANSFER_NO_DEVICE,
               "fast path status numbers follow libusb");
_Static_assert((int)FP_XFER_BULK == (int)LIBUSB_TRANSFER_TYPE_BULK &&
                   (int)FP_XFER_INTERRUPT == (int)LIBUSB_TRANSFER_TYPE_INTERRUPT,
               "fast path transfer types follow libusb");
_Static_assert(FP_ERR_NOT_SUPPORTED == LIBUSB_ERROR_NOT_SUPPORTED && FP_ERR_BUSY == LIBUSB_ERROR_BUSY,
               "fast path errors follow libusb");

struct libusb_context {
    int unused; /* every context shares the one connection below */
};

struct libusb_device {
    int refs;
    fp_dev_t info;
    uint16_t cfg_len;
    uint8_t cfg[]; /* configuration descriptor 0, cfg_len bytes */
};

struct libusb_device_handle {
    libusb_device *dev;
    uint32_t handle; /* the agent's */
};

typedef struct {
    uint64_t tag;
    uint64_t data;   /* offset in the arena */
    int cls;         /* arena block class; -1: none */
    int dir_in;
    int in_flight;
    struct libusb_transfer pub; /* last: it ends in the iso packet array */
} xfer_t;

#define XFER(t) ((xfer_t *)((char *)(t) - offsetof(xfer_t, pub)))

typedef struct { /* a non-transfer request waiting for its completion */
    int done;
    int32_t status;
    uint64_t value;
} waiter_t;

enum { SLOT_FREE, SLOT_XFER, SLOT_WAIT };

typedef struct {
    uint32_t gen;
    int kind;
    void *ptr;
} slot_t;

static struct {
    pthread_mutex_t init_lock; /* users, connect/disconnect */
    int users;                 /* live contexts */
    int conn;                  /* vsock connection to the agent */
    int shm;                   /* the section, a file on WSLg's share */
    uint8_t *base;
    fp_ctl_t *ctl;
    fp_req_t *reqs;
    fp_cpl_t *cpls;
    fp_dev_t *devs;
    uint8_t *arena;
    int dead;                  /* the agent closed the connection */
    pthread_mutex_t req_lock;  /* request ring */
    uint64_t req_head;
    pthread_mutex_t lock;      /* slots and arena */
    slot_t slots[FP_CPLS];
    uint32_t free_slots[FP_CPLS];
    int nfree;
    uint64_t bump;             /* arena space never handed out starts here */
    uint64_t *freelist[CLS_MAX + 1];
    int nfreelist[CLS_MAX + 1], capfreelist[CLS_MAX + 1];
    int ev_lock;               /* 1 while a thread handles events (events_trylock) */
    pthread_mutex_t free_lock; /* with ev_free: ev_lock was released */
    pthread_cond_t ev_free;
    uint64_t cpl_tail;         /* ev_lock */
    pthread_mutex_t wait_lock; /* with ev_cond: an event round finished */
    pthread_cond_t ev_cond;
    pthread_mutex_t list_lock; /* the section's device table */
    int wake_fd;               /* eventfd: libusb_interrupt_event_handler() wakes the event handler */
    int interrupted;
    uint64_t last_try;         /* init_lock: when the library last tried to reach the agent */
    int told;                  /* why the agent cannot be reached was printed */
} g = {
    .init_lock = PTHREAD_MUTEX_INITIALIZER,
    .conn = -1,
    .shm = -1,
    .wake_fd = -1,
    .req_lock = PTHREAD_MUTEX_INITIALIZER,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .free_lock = PTHREAD_MUTEX_INITIALIZER,
    .ev_free = PTHREAD_COND_INITIALIZER,
    .wait_lock = PTHREAD_MUTEX_INITIALIZER,
    .ev_cond = PTHREAD_COND_INITIALIZER,
    .list_lock = PTHREAD_MUTEX_INITIALIZER,
};

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void warn(const char *fmt, ...)
{
    va_list ap;
    fputs("wsl2usb fast path: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void cannot_connect(const char *fmt, ...) /* the first reason only: a program may list devices often */
{
    va_list ap;
    if (g.told++)
        return;
    fputs("wsl2usb fast path: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputs("; no USB devices listed\n", stderr);
}

/* ---- connection ------------------------------------------------------------------------ */

static int send_all(const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t k = send(g.conn, c, n, MSG_NOSIGNAL);
        if (k <= 0)
            return -1;
        c += k, n -= (size_t)k;
    }
    return 0;
}

static int recv_all(void *p, size_t n)
{
    char *c = p;
    while (n) {
        ssize_t k = recv(g.conn, c, n, 0);
        if (k <= 0)
            return -1;
        c += k, n -= (size_t)k;
    }
    return 0;
}

static void fp_disconnect(void)
{
    if (g.conn >= 0)
        close(g.conn); /* the agent closes the devices and lets go of the section */
    if (g.base)
        munmap(g.base, FP_SECTION_SIZE);
    if (g.shm >= 0)
        close(g.shm);
    g.conn = g.shm = -1;
    g.base = NULL;
    for (int c = 0; c <= CLS_MAX; c++) {
        free(g.freelist[c]);
        g.freelist[c] = NULL;
        g.nfreelist[c] = g.capfreelist[c] = 0;
    }
}

static int fp_connect(void) /* init_lock and ev_lock */
{
    struct sockaddr_vm a = {.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = WSL2USB_VSOCK_PORT};
    struct timeval limit = {0, CONNECT_TIMEOUT_MS * 1000};
    struct op_common req = {htons(USBIP_VERSION), htons(OP_REQ_FASTPATH), 0}, rep;
    const char *dir = secure_getenv("WSL2USB_SHM_DIR"); /* not from the caller of a setuid program */
    struct statfs fs;
    fp_hello_t hello;
    uint64_t rnd;
    char path[512];

    if (!dir || !*dir)
        dir = SHM_DIR;
    if (statfs(dir, &fs) || fs.f_type != FUSE_SUPER_MAGIC) { /* WSLg's virtio-fs share, not just its mount point */
        cannot_connect("WSLg's shared memory is not mounted at %s: run `wsl2usb up` (for a container: "
                       "`wsl2usb up <container>` in WSL)", dir);
        return -1;
    }
    if (getrandom(&rnd, sizeof rnd, 0) != sizeof rnd)
        rnd = now_ns() ^ (uint64_t)getpid() << 32;
    memset(&hello, 0, sizeof hello);
    snprintf(hello.name, sizeof hello.name, "w2ufp-%d-%016llx", (int)getpid(), (unsigned long long)rnd);
    hello.size = FP_SECTION_SIZE;
    snprintf(path, sizeof path, "%s/%s", dir, hello.name);
    g.shm = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (g.shm < 0 || fallocate(g.shm, 0, 0, FP_SECTION_SIZE)) { /* sections take their size from fallocate */
        cannot_connect("no shared memory at %s (%s): run `wsl2usb up`", path, strerror(errno));
        fp_disconnect();
        return -1;
    }
    g.base = mmap(NULL, FP_SECTION_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g.shm, 0);
    if (g.base == MAP_FAILED) {
        g.base = NULL;
        cannot_connect("cannot map %s: %s", path, strerror(errno));
        fp_disconnect();
        return -1;
    }
    g.ctl = (fp_ctl_t *)g.base;
    g.reqs = (fp_req_t *)(g.base + FP_REQ_OFF);
    g.cpls = (fp_cpl_t *)(g.base + FP_CPL_OFF);
    g.devs = (fp_dev_t *)(g.base + FP_DEV_OFF);
    g.arena = g.base + FP_ARENA_OFF;
    memset(g.base, 0, sizeof *g.ctl);
    fp_store(&g.ctl->version.v, FP_VERSION);
    fp_store(&g.ctl->magic.v, FP_MAGIC);

    g.conn = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g.conn >= 0) /* without an agent, connect() otherwise takes 2 s to give up */
        setsockopt(g.conn, AF_VSOCK, SO_VM_SOCKETS_CONNECT_TIMEOUT, &limit, sizeof limit);
    if (g.conn < 0 || connect(g.conn, (struct sockaddr *)&a, sizeof a)) {
        cannot_connect("cannot reach wsl2usb on Windows (%s): run `wsl2usb up`", strerror(errno));
        fp_disconnect();
        return -1;
    }
    if (send_all(&req, sizeof req) || send_all(&hello, sizeof hello) || recv_all(&rep, sizeof rep) ||
        ntohs(rep.code) != OP_REP_FASTPATH || rep.status) {
        cannot_connect("wsl2usb on Windows refused the fast path (an older version, or it cannot open the section; "
                       "see its log)");
        fp_disconnect();
        return -1;
    }
    g.dead = 0;
    g.req_head = g.cpl_tail = g.bump = 0;
    g.nfree = FP_CPLS;
    for (int i = 0; i < FP_CPLS; i++) {
        g.slots[i].kind = SLOT_FREE;
        g.free_slots[i] = FP_CPLS - 1 - (uint32_t)i;
    }
    return 0;
}

/* ---- slots (completion tags) and the data arena ---------------------------------------------- */

static uint64_t slot_alloc(int kind, void *ptr) /* tag, or 0 if every slot is busy */
{
    uint64_t tag = 0;

    pthread_mutex_lock(&g.lock);
    if (g.nfree) {
        uint32_t i = g.free_slots[--g.nfree];
        slot_t *s = &g.slots[i];
        if (!++s->gen) /* tags are never 0 */
            s->gen = 1;
        s->kind = kind;
        s->ptr = ptr;
        tag = (uint64_t)s->gen << 32 | i;
    }
    pthread_mutex_unlock(&g.lock);
    return tag;
}

static void *slot_take(uint64_t tag, int *kind) /* the slot's owner, slot freed; NULL if unknown */
{
    uint32_t i = (uint32_t)tag;
    void *ptr = NULL;

    pthread_mutex_lock(&g.lock);
    if (i < FP_CPLS && g.slots[i].kind != SLOT_FREE && g.slots[i].gen == (uint32_t)(tag >> 32)) {
        *kind = g.slots[i].kind;
        ptr = g.slots[i].ptr;
        g.slots[i].kind = SLOT_FREE;
        g.free_slots[g.nfree++] = i;
    }
    pthread_mutex_unlock(&g.lock);
    return ptr;
}

/* Blocks of 2^cls bytes: the same size again from its free list, else new space,
 * else any larger free block. Caller holds g.lock. */
static int arena_alloc(uint32_t len, uint64_t *off, int *cls)
{
    int c = CLS_MIN;

    while (c <= CLS_MAX && (1u << c) < len)
        c++;
    if (c > CLS_MAX)
        return -1;
    if (g.nfreelist[c]) {
        *off = g.freelist[c][--g.nfreelist[c]];
        *cls = c;
        return 0;
    }
    if (g.bump + (1ull << c) <= FP_ARENA_SIZE) {
        *off = g.bump;
        g.bump += 1ull << c;
        *cls = c;
        return 0;
    }
    for (int k = c + 1; k <= CLS_MAX; k++) {
        if (g.nfreelist[k]) {
            *off = g.freelist[k][--g.nfreelist[k]];
            *cls = k;
            return 0;
        }
    }
    return -1;
}

static void arena_free(uint64_t off, int cls) /* caller holds g.lock */
{
    if (g.nfreelist[cls] == g.capfreelist[cls]) {
        int cap = g.capfreelist[cls] ? 2 * g.capfreelist[cls] : 64;
        uint64_t *list = realloc(g.freelist[cls], (size_t)cap * sizeof *list);
        if (!list)
            return; /* the block is lost; allocation still works */
        g.freelist[cls] = list;
        g.capfreelist[cls] = cap;
    }
    g.freelist[cls][g.nfreelist[cls]++] = off;
}

/* ---- requests ------------------------------------------------------------------------------ */

static void ring_agent(void)
{
    fp_fence();
    if (fp_load(&g.ctl->srv_sleeping.v))
        send(g.conn, "w", 1, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static int fp_post(const fp_req_t *r)
{
    uint64_t start = 0;

    pthread_mutex_lock(&g.req_lock);
    while (!g.dead && g.req_head - fp_load(&g.ctl->req_tail.v) >= FP_REQS) {
        if (!start) {
            start = now_ns();
        } else if (now_ns() - start > POST_WAIT_NS) {
            pthread_mutex_unlock(&g.req_lock);
            return LIBUSB_ERROR_IO;
        }
        ring_agent();
        fp_relax();
    }
    if (g.dead) {
        pthread_mutex_unlock(&g.req_lock);
        return LIBUSB_ERROR_NO_DEVICE;
    }
    memcpy(&g.reqs[g.req_head % FP_REQS], r, sizeof *r);
    fp_store(&g.ctl->req_head.v, ++g.req_head);
    pthread_mutex_unlock(&g.req_lock);
    ring_agent();
    return 0;
}

/* ---- events ------------------------------------------------------------------------------ */

static void finish_transfer(xfer_t *x, const fp_cpl_t *c) /* ev_lock */
{
    struct libusb_transfer *t = &x->pub;
    int control = t->type == LIBUSB_TRANSFER_TYPE_CONTROL;
    uint8_t flags = t->flags;
    uint32_t actual = 0;

    t->status = c->status >= LIBUSB_TRANSFER_COMPLETED && c->status <= LIBUSB_TRANSFER_OVERFLOW
                    ? (enum libusb_transfer_status)c->status
                    : LIBUSB_TRANSFER_ERROR;
    if (x->cls >= 0) {
        uint32_t room = (uint32_t)t->length - (control ? LIBUSB_CONTROL_SETUP_SIZE : 0);
        actual = c->actual < room ? c->actual : room;
        if (x->dir_in && actual)
            memcpy(t->buffer + (control ? LIBUSB_CONTROL_SETUP_SIZE : 0), g.arena + x->data, actual);
        pthread_mutex_lock(&g.lock);
        arena_free(x->data, x->cls);
        pthread_mutex_unlock(&g.lock);
        x->cls = -1;
    }
    t->actual_length = (int)actual;
    __atomic_store_n(&x->in_flight, 0, __ATOMIC_RELEASE);
    if (t->callback)
        t->callback(t);
    if (flags & LIBUSB_TRANSFER_FREE_TRANSFER)
        libusb_free_transfer(t);
}

static void dispatch(const fp_cpl_t *c) /* ev_lock */
{
    int kind = SLOT_FREE;
    void *owner = slot_take(c->tag, &kind);

    if (kind == SLOT_XFER) {
        finish_transfer(owner, c);
    } else if (kind == SLOT_WAIT) {
        waiter_t *w = owner;
        w->status = c->status;
        w->value = c->value;
        __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
    }
}

static int take_completions(void) /* ev_lock; how many */
{
    int n = 0;
    uint64_t head;

    while ((head = fp_load(&g.ctl->cpl_head.v)) != g.cpl_tail) {
        while (g.cpl_tail != head) {
            fp_cpl_t c;
            memcpy(&c, &g.cpls[g.cpl_tail % FP_CPLS], sizeof c);
            fp_store(&g.ctl->cpl_tail.v, ++g.cpl_tail);
            dispatch(&c);
            n++;
        }
    }
    return n;
}

/* The agent is gone: everything outstanding fails, later calls fail fast. ev_lock. */
static void connection_lost(void)
{
    if (g.dead)
        return;
    take_completions();
    g.dead = 1;
    warn("the agent closed the connection; transfers fail with LIBUSB_TRANSFER_NO_DEVICE");
    for (uint32_t i = 0; i < FP_CPLS; i++) {
        fp_cpl_t c;
        int kind;
        pthread_mutex_lock(&g.lock);
        kind = g.slots[i].kind;
        c.tag = (uint64_t)g.slots[i].gen << 32 | i;
        pthread_mutex_unlock(&g.lock);
        if (kind == SLOT_FREE)
            continue;
        c.status = kind == SLOT_XFER ? LIBUSB_TRANSFER_NO_DEVICE : LIBUSB_ERROR_NO_DEVICE;
        c.actual = 0;
        c.value = 0;
        dispatch(&c);
    }
}

static int wait_ms(uint64_t deadline) /* until deadline, at most 100 ms */
{
    uint64_t now = now_ns();
    int ms = deadline <= now ? 0 : (int)((deadline - now + 999999) / 1000000);
    return ms < 100 ? ms : 100;
}

/* Sleep until the agent writes a wake-up byte, an interrupt, `deadline`, or 100 ms. ev_lock. */
static void sleep_for_completions(uint64_t deadline)
{
    struct pollfd p[2] = {{g.conn, POLLIN, 0}, {g.wake_fd, POLLIN, 0}};
    eventfd_t v;

    fp_store(&g.ctl->cli_sleeping.v, 1);
    fp_fence();
    if (fp_load(&g.ctl->cpl_head.v) == g.cpl_tail && poll(p, 2, wait_ms(deadline)) > 0 && p[1].revents)
        eventfd_read(g.wake_fd, &v); /* libusb_interrupt_event_handler() set g.interrupted first */
    if (p[0].revents) {
        char buf[64];
        ssize_t k;
        while ((k = recv(g.conn, buf, sizeof buf, MSG_DONTWAIT)) > 0)
            ;
        if (k == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            fp_store(&g.ctl->cli_sleeping.v, 0);
            connection_lost();
            return;
        }
    }
    fp_store(&g.ctl->cli_sleeping.v, 0);
}

/* Handle events until something completed (done == NULL), *done is set, or
 * deadline. Polls for FP_SPIN_NS after each completion, then sleeps. ev_lock. */
static void handle_events(uint64_t deadline, int *done)
{
    uint64_t busy = now_ns();

    for (;;) {
        if (take_completions()) {
            if (!done || __atomic_load_n(done, __ATOMIC_ACQUIRE))
                return;
            busy = now_ns();
        }
        if ((done && __atomic_load_n(done, __ATOMIC_ACQUIRE)) || g.dead || now_ns() >= deadline ||
            __atomic_exchange_n(&g.interrupted, 0, __ATOMIC_ACQ_REL))
            return;
        if (now_ns() - busy < FP_SPIN_NS) {
            fp_relax();
            continue;
        }
        sleep_for_completions(deadline);
        busy = now_ns();
    }
}

/* Nothing can complete (no agent): wait like an idle event loop, at most 100 ms; an interrupt ends it. */
static void idle_wait(uint64_t deadline)
{
    struct pollfd p = {g.wake_fd, POLLIN, 0};
    eventfd_t v;

    if (poll(&p, 1, wait_ms(deadline)) > 0)
        eventfd_read(g.wake_fd, &v);
    __atomic_store_n(&g.interrupted, 0, __ATOMIC_RELEASE);
}

static void round_done(void)
{
    pthread_mutex_lock(&g.wait_lock);
    pthread_cond_broadcast(&g.ev_cond);
    pthread_mutex_unlock(&g.wait_lock);
}

/* The event lock is a flag, not a mutex: glibc before 2.34 has
 * pthread_mutex_trylock in libpthread, and a library linked on a newer glibc
 * names libc for it, so it would not load in a container with an older glibc.
 * Waiting threads sleep on ev_free, which every release broadcasts. Like the
 * mutex it replaces, it never takes wait_lock, which callers may hold. */
static int events_trylock(void) /* 1 if this thread now handles events */
{
    int unlocked = 0;
    return __atomic_compare_exchange_n(&g.ev_lock, &unlocked, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void events_lock(void)
{
    pthread_mutex_lock(&g.free_lock);
    while (!events_trylock())
        pthread_cond_wait(&g.ev_free, &g.free_lock);
    pthread_mutex_unlock(&g.free_lock);
}

static void events_unlock(void)
{
    __atomic_store_n(&g.ev_lock, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g.free_lock);
    pthread_cond_broadcast(&g.ev_free);
    pthread_mutex_unlock(&g.free_lock);
}

static struct timespec realtime_in(uint64_t ns) /* for pthread_cond_timedwait() */
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    ts.tv_nsec += (long)(ns % 1000000000ull);
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    return ts;
}

static void await_round(uint64_t ns) /* another thread handles events: wait for its round */
{
    struct timespec ts = realtime_in(ns);

    pthread_mutex_lock(&g.wait_lock);
    pthread_cond_timedwait(&g.ev_cond, &g.wait_lock, &ts);
    pthread_mutex_unlock(&g.wait_lock);
}

/* Wait for *done, handling events whenever no other thread does. */
static void wait_done(int *done)
{
    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)) {
        if (events_trylock()) {
            handle_events(now_ns() + WAIT_SLICE_NS, done);
            events_unlock();
            round_done();
        } else {
            await_round(1000000);
        }
    }
}

/* Post a request that is not a transfer and wait for its result. */
static int call(fp_req_t *r, waiter_t *w)
{
    int kind, err;

    memset(w, 0, sizeof *w);
    if (g.dead || !g.base)
        return LIBUSB_ERROR_NO_DEVICE;
    if (!(r->tag = slot_alloc(SLOT_WAIT, w)))
        return LIBUSB_ERROR_NO_MEM;
    if ((err = fp_post(r))) {
        slot_take(r->tag, &kind);
        return err;
    }
    wait_done(&w->done);
    return w->status;
}

/* ---- library and devices --------------------------------------------------------------------- */

int LIBUSB_CALL libusb_init(libusb_context **ctx)
{
    int r = 0;

    pthread_mutex_lock(&g.init_lock);
    if (g.wake_fd < 0 && (g.wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0)
        r = LIBUSB_ERROR_OTHER;
    else if (ctx && !(*ctx = calloc(1, sizeof **ctx)))
        r = LIBUSB_ERROR_NO_MEM;
    else
        g.users++;
    pthread_mutex_unlock(&g.init_lock);
    return r;
}

int LIBUSB_CALL libusb_init_context(libusb_context **ctx, const struct libusb_init_option options[], int num_options)
{
    (void)options, (void)num_options; /* log levels and the like: nothing to configure */
    return libusb_init(ctx);
}

void LIBUSB_CALL libusb_exit(libusb_context *ctx)
{
    pthread_mutex_lock(&g.init_lock);
    free(ctx);
    if (g.users && !--g.users) {
        fp_disconnect();
        close(g.wake_fd);
        g.wake_fd = -1;
        g.last_try = 0;
    }
    pthread_mutex_unlock(&g.init_lock);
}

int LIBUSB_CALL libusb_set_option(libusb_context *ctx, enum libusb_option option, ...)
{
    (void)ctx, (void)option; /* log level, Windows backends: nothing to do */
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_set_debug(libusb_context *ctx, int level)
{
    (void)ctx, (void)level;
}

const struct libusb_version *LIBUSB_CALL libusb_get_version(void)
{
    static const struct libusb_version v = {1, 0, 28, 0, "", "wsl2usb fast path"};
    return &v;
}

int LIBUSB_CALL libusb_has_capability(uint32_t capability)
{
    return capability == LIBUSB_CAP_HAS_CAPABILITY;
}

const char *LIBUSB_CALL libusb_error_name(int code)
{
    switch (code) {
    case LIBUSB_SUCCESS: return "LIBUSB_SUCCESS / LIBUSB_TRANSFER_COMPLETED";
    case LIBUSB_ERROR_IO: return "LIBUSB_ERROR_IO";
    case LIBUSB_ERROR_INVALID_PARAM: return "LIBUSB_ERROR_INVALID_PARAM";
    case LIBUSB_ERROR_ACCESS: return "LIBUSB_ERROR_ACCESS";
    case LIBUSB_ERROR_NO_DEVICE: return "LIBUSB_ERROR_NO_DEVICE";
    case LIBUSB_ERROR_NOT_FOUND: return "LIBUSB_ERROR_NOT_FOUND";
    case LIBUSB_ERROR_BUSY: return "LIBUSB_ERROR_BUSY";
    case LIBUSB_ERROR_TIMEOUT: return "LIBUSB_ERROR_TIMEOUT";
    case LIBUSB_ERROR_OVERFLOW: return "LIBUSB_ERROR_OVERFLOW";
    case LIBUSB_ERROR_PIPE: return "LIBUSB_ERROR_PIPE";
    case LIBUSB_ERROR_INTERRUPTED: return "LIBUSB_ERROR_INTERRUPTED";
    case LIBUSB_ERROR_NO_MEM: return "LIBUSB_ERROR_NO_MEM";
    case LIBUSB_ERROR_NOT_SUPPORTED: return "LIBUSB_ERROR_NOT_SUPPORTED";
    case LIBUSB_ERROR_OTHER: return "LIBUSB_ERROR_OTHER";
    case LIBUSB_TRANSFER_ERROR: return "LIBUSB_TRANSFER_ERROR";
    case LIBUSB_TRANSFER_TIMED_OUT: return "LIBUSB_TRANSFER_TIMED_OUT";
    case LIBUSB_TRANSFER_CANCELLED: return "LIBUSB_TRANSFER_CANCELLED";
    case LIBUSB_TRANSFER_STALL: return "LIBUSB_TRANSFER_STALL";
    case LIBUSB_TRANSFER_NO_DEVICE: return "LIBUSB_TRANSFER_NO_DEVICE";
    case LIBUSB_TRANSFER_OVERFLOW: return "LIBUSB_TRANSFER_OVERFLOW";
    default: return "**UNKNOWN**";
    }
}

const char *LIBUSB_CALL libusb_strerror(int errcode)
{
    return libusb_error_name(errcode);
}

/* Connect at the first device list (see the top of the file); one attempt per RETRY_NS. */
static int connected(void)
{
    pthread_mutex_lock(&g.init_lock);
    if (!g.base && g.users && (!g.last_try || now_ns() - g.last_try >= RETRY_NS)) {
        g.last_try = now_ns();
        events_lock(); /* an event handler must not see a half-made connection */
        fp_connect();
        events_unlock();
    }
    pthread_mutex_unlock(&g.init_lock);
    return g.base != NULL;
}

ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    libusb_device **devs;
    fp_req_t r;
    waiter_t w;
    int n, st;

    (void)ctx;
    if (!connected() || g.dead) /* no agent: no devices, like a machine with nothing plugged in */
        return (*list = calloc(1, sizeof **list)) ? 0 : LIBUSB_ERROR_NO_MEM;
    memset(&r, 0, sizeof r);
    r.op = FP_OP_LIST;
    pthread_mutex_lock(&g.list_lock);
    if ((st = call(&r, &w)) < 0) {
        pthread_mutex_unlock(&g.list_lock);
        return st;
    }
    n = w.value < FP_MAX_DEVICES ? (int)w.value : FP_MAX_DEVICES;
    if (!(devs = calloc((size_t)n + 1, sizeof *devs))) {
        pthread_mutex_unlock(&g.list_lock);
        return LIBUSB_ERROR_NO_MEM;
    }
    for (int i = 0; i < n; i++) {
        uint16_t len = g.devs[i].cfg_len <= FP_CFG_SIZE ? g.devs[i].cfg_len : 0;
        if (!(devs[i] = calloc(1, sizeof **devs + len))) {
            pthread_mutex_unlock(&g.list_lock);
            libusb_free_device_list(devs, 1);
            return LIBUSB_ERROR_NO_MEM;
        }
        devs[i]->refs = 1;
        memcpy(&devs[i]->info, &g.devs[i], sizeof devs[i]->info);
        devs[i]->info.busid[sizeof devs[i]->info.busid - 1] = 0;
        devs[i]->cfg_len = len;
        memcpy(devs[i]->cfg, g.base + FP_CFG_OFF + (size_t)i * FP_CFG_SIZE, len);
    }
    pthread_mutex_unlock(&g.list_lock);
    *list = devs;
    return n;
}

libusb_device *LIBUSB_CALL libusb_ref_device(libusb_device *dev)
{
    __atomic_add_fetch(&dev->refs, 1, __ATOMIC_RELAXED);
    return dev;
}

void LIBUSB_CALL libusb_unref_device(libusb_device *dev)
{
    if (dev && !__atomic_sub_fetch(&dev->refs, 1, __ATOMIC_ACQ_REL))
        free(dev);
}

void LIBUSB_CALL libusb_free_device_list(libusb_device **list, int unref_devices)
{
    if (!list)
        return;
    for (int i = 0; unref_devices && list[i]; i++)
        libusb_unref_device(list[i]);
    free(list);
}

int LIBUSB_CALL libusb_get_device_descriptor(libusb_device *dev, struct libusb_device_descriptor *d)
{
    const uint8_t *b = dev->info.desc;

    d->bLength = b[0];
    d->bDescriptorType = b[1];
    d->bcdUSB = (uint16_t)(b[2] | b[3] << 8);
    d->bDeviceClass = b[4];
    d->bDeviceSubClass = b[5];
    d->bDeviceProtocol = b[6];
    d->bMaxPacketSize0 = b[7];
    d->idVendor = (uint16_t)(b[8] | b[9] << 8);
    d->idProduct = (uint16_t)(b[10] | b[11] << 8);
    d->bcdDevice = (uint16_t)(b[12] | b[13] << 8);
    d->iManufacturer = b[14];
    d->iProduct = b[15];
    d->iSerialNumber = b[16];
    d->bNumConfigurations = b[17];
    return LIBUSB_SUCCESS;
}

uint8_t LIBUSB_CALL libusb_get_bus_number(libusb_device *dev)
{
    return dev->info.bus;
}

uint8_t LIBUSB_CALL libusb_get_port_number(libusb_device *dev)
{
    return dev->info.port;
}

uint8_t LIBUSB_CALL libusb_get_device_address(libusb_device *dev)
{
    return dev->info.port;
}

int LIBUSB_CALL libusb_get_device_speed(libusb_device *dev)
{
    return dev->info.speed;
}

int LIBUSB_CALL libusb_get_port_numbers(libusb_device *dev, uint8_t *port_numbers, int port_numbers_len)
{
    if (port_numbers_len <= 0)
        return LIBUSB_ERROR_INVALID_PARAM;
    port_numbers[0] = dev->info.port; /* the agent knows the hub port, not the whole path from the root */
    return 1;
}

int LIBUSB_CALL libusb_get_port_path(libusb_context *ctx, libusb_device *dev, uint8_t *path, uint8_t path_length)
{
    (void)ctx;
    return libusb_get_port_numbers(dev, path, path_length);
}

libusb_device *LIBUSB_CALL libusb_get_parent(libusb_device *dev)
{
    (void)dev;
    return NULL; /* hubs are not listed */
}

/* ---- configuration descriptors ------------------------------------------------------------- */

/* Parsed like libusb does: interfaces in order, each with its alternate
 * settings and their endpoints; the class- and vendor-specific descriptors
 * that follow an item become its `extra` bytes. The bytes come from the
 * device, so every length is checked; malformed input ends the parse and
 * keeps what came before it. */
typedef struct {
    const uint8_t *p;
    int len, pos, err;
} parse_t;

static int at(const parse_t *ps, uint8_t type, int min) /* a well-formed `type` descriptor at pos? */
{
    const uint8_t *d = ps->p + ps->pos;
    return ps->len - ps->pos >= min && d[0] >= min && d[0] <= ps->len - ps->pos && d[1] == type;
}

static void take_extra(parse_t *ps, const unsigned char **extra, int *extra_length) /* appends */
{
    int start = ps->pos, n;
    unsigned char *e;

    while (ps->len - ps->pos >= 2 && ps->p[ps->pos] >= 2 && ps->p[ps->pos] <= ps->len - ps->pos) {
        uint8_t type = ps->p[ps->pos + 1];
        if (type == LIBUSB_DT_DEVICE || type == LIBUSB_DT_CONFIG || type == LIBUSB_DT_INTERFACE ||
            type == LIBUSB_DT_ENDPOINT)
            break;
        ps->pos += ps->p[ps->pos];
    }
    if (!(n = ps->pos - start))
        return;
    if (!(e = realloc((void *)*extra, (size_t)(*extra_length + n)))) {
        ps->err = LIBUSB_ERROR_NO_MEM;
        return;
    }
    memcpy(e + *extra_length, ps->p + start, (size_t)n);
    *extra = e;
    *extra_length += n;
}

static void parse_endpoints(parse_t *ps, struct libusb_interface_descriptor *alt)
{
    struct libusb_endpoint_descriptor *eps = calloc(alt->bNumEndpoints, sizeof *eps);
    int n = 0;

    if (!eps) {
        ps->err = LIBUSB_ERROR_NO_MEM;
        alt->bNumEndpoints = 0;
        return;
    }
    alt->endpoint = eps;
    for (; n < alt->bNumEndpoints && !ps->err && at(ps, LIBUSB_DT_ENDPOINT, LIBUSB_DT_ENDPOINT_SIZE); n++) {
        const uint8_t *d = ps->p + ps->pos;
        struct libusb_endpoint_descriptor *ep = &eps[n];
        ep->bLength = d[0];
        ep->bDescriptorType = d[1];
        ep->bEndpointAddress = d[2];
        ep->bmAttributes = d[3];
        ep->wMaxPacketSize = (uint16_t)(d[4] | d[5] << 8);
        ep->bInterval = d[6];
        if (d[0] >= LIBUSB_DT_ENDPOINT_AUDIO_SIZE) {
            ep->bRefresh = d[7];
            ep->bSynchAddress = d[8];
        }
        ps->pos += d[0];
        take_extra(ps, &ep->extra, &ep->extra_length);
    }
    alt->bNumEndpoints = (uint8_t)n;
}

static void parse_interface(parse_t *ps, struct libusb_interface *itf) /* its alternate settings */
{
    while (!ps->err && at(ps, LIBUSB_DT_INTERFACE, LIBUSB_DT_INTERFACE_SIZE) &&
           (!itf->num_altsetting || ps->p[ps->pos + 2] == itf->altsetting[0].bInterfaceNumber)) {
        const uint8_t *d = ps->p + ps->pos;
        struct libusb_interface_descriptor *alts, *a;

        if (!(alts = realloc((void *)itf->altsetting, (size_t)(itf->num_altsetting + 1) * sizeof *alts))) {
            ps->err = LIBUSB_ERROR_NO_MEM;
            return;
        }
        itf->altsetting = alts;
        a = &alts[itf->num_altsetting++];
        memset(a, 0, sizeof *a);
        a->bLength = d[0];
        a->bDescriptorType = d[1];
        a->bInterfaceNumber = d[2];
        a->bAlternateSetting = d[3];
        a->bNumEndpoints = d[4];
        a->bInterfaceClass = d[5];
        a->bInterfaceSubClass = d[6];
        a->bInterfaceProtocol = d[7];
        a->iInterface = d[8];
        ps->pos += d[0];
        take_extra(ps, &a->extra, &a->extra_length);
        if (a->bNumEndpoints && !ps->err)
            parse_endpoints(ps, a);
    }
}

void LIBUSB_CALL libusb_free_config_descriptor(struct libusb_config_descriptor *config)
{
    if (!config)
        return;
    for (int i = 0; config->interface && i < config->bNumInterfaces; i++) {
        const struct libusb_interface *itf = &config->interface[i];
        for (int a = 0; a < itf->num_altsetting; a++) {
            const struct libusb_interface_descriptor *alt = &itf->altsetting[a];
            for (int e = 0; alt->endpoint && e < alt->bNumEndpoints; e++)
                free((void *)alt->endpoint[e].extra);
            free((void *)alt->endpoint);
            free((void *)alt->extra);
        }
        free((void *)itf->altsetting);
    }
    free((void *)config->interface);
    free((void *)config->extra);
    free(config);
}

static int parse_config(const libusb_device *dev, struct libusb_config_descriptor **config)
{
    parse_t ps = {dev->cfg, dev->cfg_len, 0, 0};
    struct libusb_config_descriptor *c;
    struct libusb_interface *ifs;
    int n = 0;

    if (!at(&ps, LIBUSB_DT_CONFIG, LIBUSB_DT_CONFIG_SIZE))
        return LIBUSB_ERROR_IO;
    if (!(c = calloc(1, sizeof *c)))
        return LIBUSB_ERROR_NO_MEM;
    c->bLength = ps.p[0];
    c->bDescriptorType = ps.p[1];
    c->wTotalLength = (uint16_t)(ps.p[2] | ps.p[3] << 8);
    c->bNumInterfaces = ps.p[4];
    c->bConfigurationValue = ps.p[5];
    c->iConfiguration = ps.p[6];
    c->bmAttributes = ps.p[7];
    c->MaxPower = ps.p[8];
    if (c->wTotalLength < ps.len)
        ps.len = c->wTotalLength;
    ps.pos = ps.p[0];
    if (!(ifs = calloc(c->bNumInterfaces ? c->bNumInterfaces : 1, sizeof *ifs))) {
        free(c);
        return LIBUSB_ERROR_NO_MEM;
    }
    c->interface = ifs;
    for (; n < c->bNumInterfaces && !ps.err; n++) {
        take_extra(&ps, &c->extra, &c->extra_length);
        parse_interface(&ps, &ifs[n]);
        if (!ifs[n].num_altsetting)
            break;
    }
    c->bNumInterfaces = (uint8_t)n;
    if (ps.err) {
        libusb_free_config_descriptor(c);
        return ps.err;
    }
    *config = c;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_config_descriptor(libusb_device *dev, uint8_t config_index,
                                             struct libusb_config_descriptor **config)
{
    if (config_index != 0 || !dev->cfg_len) /* the agent reads configuration 0 from the hub */
        return LIBUSB_ERROR_NOT_FOUND;
    return parse_config(dev, config);
}

int LIBUSB_CALL libusb_get_config_descriptor_by_value(libusb_device *dev, uint8_t bConfigurationValue,
                                                      struct libusb_config_descriptor **config)
{
    if (dev->cfg_len < LIBUSB_DT_CONFIG_SIZE || dev->cfg[5] != bConfigurationValue)
        return LIBUSB_ERROR_NOT_FOUND;
    return parse_config(dev, config);
}

int LIBUSB_CALL libusb_get_active_config_descriptor(libusb_device *dev, struct libusb_config_descriptor **config)
{
    if (!dev->info.config) /* unconfigured */
        return LIBUSB_ERROR_NOT_FOUND;
    return libusb_get_config_descriptor_by_value(dev, dev->info.config, config);
}

int LIBUSB_CALL libusb_get_ss_endpoint_companion_descriptor(libusb_context *ctx,
                                                            const struct libusb_endpoint_descriptor *endpoint,
                                                            struct libusb_ss_endpoint_companion_descriptor **ep_comp)
{
    parse_t ps = {endpoint->extra, endpoint->extra_length, 0, 0};

    (void)ctx;
    while (ps.len - ps.pos >= 2 && ps.p[ps.pos] >= 2 && ps.p[ps.pos] <= ps.len - ps.pos) {
        if (at(&ps, LIBUSB_DT_SS_ENDPOINT_COMPANION, LIBUSB_DT_SS_ENDPOINT_COMPANION_SIZE)) {
            const uint8_t *d = ps.p + ps.pos;
            struct libusb_ss_endpoint_companion_descriptor *c = malloc(sizeof *c);
            if (!c)
                return LIBUSB_ERROR_NO_MEM;
            c->bLength = d[0];
            c->bDescriptorType = d[1];
            c->bMaxBurst = d[2];
            c->bmAttributes = d[3];
            c->wBytesPerInterval = (uint16_t)(d[4] | d[5] << 8);
            *ep_comp = c;
            return LIBUSB_SUCCESS;
        }
        ps.pos += ps.p[ps.pos];
    }
    return LIBUSB_ERROR_NOT_FOUND;
}

void LIBUSB_CALL libusb_free_ss_endpoint_companion_descriptor(struct libusb_ss_endpoint_companion_descriptor *ep_comp)
{
    free(ep_comp);
}

int LIBUSB_CALL libusb_get_interface_association_descriptors(
    libusb_device *dev, uint8_t config_index, struct libusb_interface_association_descriptor_array **iad_array)
{
    parse_t ps = {dev->cfg, dev->cfg_len, 0, 0};
    struct libusb_interface_association_descriptor_array *arr;
    struct libusb_interface_association_descriptor *iads = NULL;
    int n = 0;

    if (config_index != 0 || !at(&ps, LIBUSB_DT_CONFIG, LIBUSB_DT_CONFIG_SIZE))
        return LIBUSB_ERROR_NOT_FOUND;
    if (!(arr = calloc(1, sizeof *arr)))
        return LIBUSB_ERROR_NO_MEM;
    for (; ps.len - ps.pos >= 2 && ps.p[ps.pos] >= 2 && ps.p[ps.pos] <= ps.len - ps.pos; ps.pos += ps.p[ps.pos]) {
        const uint8_t *d = ps.p + ps.pos;
        struct libusb_interface_association_descriptor *more;
        if (!at(&ps, LIBUSB_DT_INTERFACE_ASSOCIATION, LIBUSB_DT_INTERFACE_ASSOCIATION_SIZE))
            continue;
        if (!(more = realloc(iads, (size_t)(n + 1) * sizeof *iads))) {
            free(iads);
            free(arr);
            return LIBUSB_ERROR_NO_MEM;
        }
        iads = more;
        memcpy(&iads[n++], d, LIBUSB_DT_INTERFACE_ASSOCIATION_SIZE); /* eight byte fields in descriptor order */
    }
    arr->iad = iads;
    arr->length = n;
    *iad_array = arr;
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_active_interface_association_descriptors(
    libusb_device *dev, struct libusb_interface_association_descriptor_array **iad_array)
{
    if (!dev->info.config || dev->cfg_len < LIBUSB_DT_CONFIG_SIZE || dev->cfg[5] != dev->info.config)
        return LIBUSB_ERROR_NOT_FOUND;
    return libusb_get_interface_association_descriptors(dev, 0, iad_array);
}

void LIBUSB_CALL libusb_free_interface_association_descriptors(
    struct libusb_interface_association_descriptor_array *iad_array)
{
    if (iad_array)
        free((void *)iad_array->iad);
    free(iad_array);
}

/* wMaxPacketSize (iso = 0) or the bytes per service interval (iso = 1) of an
 * endpoint in the active configuration; iface/alt < 0 match any. */
static int packet_size(libusb_device *dev, int iface, int alt, unsigned char endpoint, int iso)
{
    struct libusb_config_descriptor *c;
    int r = libusb_get_active_config_descriptor(dev, &c);

    if (r)
        return r;
    r = LIBUSB_ERROR_NOT_FOUND;
    for (int i = 0; i < c->bNumInterfaces && r == LIBUSB_ERROR_NOT_FOUND; i++) {
        for (int a = 0; a < c->interface[i].num_altsetting && r == LIBUSB_ERROR_NOT_FOUND; a++) {
            const struct libusb_interface_descriptor *d = &c->interface[i].altsetting[a];
            if ((iface >= 0 && d->bInterfaceNumber != iface) || (alt >= 0 && d->bAlternateSetting != alt))
                continue;
            for (int e = 0; e < d->bNumEndpoints && r == LIBUSB_ERROR_NOT_FOUND; e++) {
                const struct libusb_endpoint_descriptor *ep = &d->endpoint[e];
                struct libusb_ss_endpoint_companion_descriptor *comp;
                int type = ep->bmAttributes & 3;
                if (ep->bEndpointAddress != endpoint)
                    continue;
                if (!iso) {
                    r = ep->wMaxPacketSize;
                } else if (dev->info.speed >= LIBUSB_SPEED_SUPER &&
                           !libusb_get_ss_endpoint_companion_descriptor(NULL, ep, &comp)) {
                    r = comp->wBytesPerInterval;
                    free(comp);
                } else { /* wMaxPacketSize: bits 0-10 the size, 11-12 extra packets per microframe */
                    r = ep->wMaxPacketSize & 0x7FF;
                    if (type == LIBUSB_ENDPOINT_TRANSFER_TYPE_ISOCHRONOUS ||
                        type == LIBUSB_ENDPOINT_TRANSFER_TYPE_INTERRUPT)
                        r *= 1 + (ep->wMaxPacketSize >> 11 & 3);
                }
            }
        }
    }
    libusb_free_config_descriptor(c);
    return r;
}

int LIBUSB_CALL libusb_get_max_packet_size(libusb_device *dev, unsigned char endpoint)
{
    return packet_size(dev, -1, -1, endpoint, 0);
}

int LIBUSB_CALL libusb_get_max_iso_packet_size(libusb_device *dev, unsigned char endpoint)
{
    return packet_size(dev, -1, -1, endpoint, 1);
}

int LIBUSB_CALL libusb_get_max_alt_packet_size(libusb_device *dev, int interface_number, int alternate_setting,
                                               unsigned char endpoint)
{
    return packet_size(dev, interface_number, alternate_setting, endpoint, 1);
}

/* ---- device handles --------------------------------------------------------------------- */

static int handle_op(libusb_device_handle *h, uint32_t op, uint16_t arg)
{
    fp_req_t r;
    waiter_t w;

    memset(&r, 0, sizeof r);
    r.op = op;
    r.handle = h->handle;
    r.arg = arg;
    return call(&r, &w);
}

int LIBUSB_CALL libusb_open(libusb_device *dev, libusb_device_handle **out)
{
    libusb_device_handle *h;
    fp_req_t r;
    waiter_t w;
    int st;

    memset(&r, 0, sizeof r);
    r.op = FP_OP_OPEN;
    memcpy(r.busid, dev->info.busid, sizeof r.busid);
    if ((st = call(&r, &w)) < 0)
        return st;
    if (!(h = calloc(1, sizeof *h))) {
        memset(&r, 0, sizeof r);
        r.op = FP_OP_CLOSE;
        r.handle = (uint32_t)w.value;
        call(&r, &w);
        return LIBUSB_ERROR_NO_MEM;
    }
    h->dev = libusb_ref_device(dev);
    h->handle = (uint32_t)w.value;
    *out = h;
    return LIBUSB_SUCCESS;
}

void LIBUSB_CALL libusb_close(libusb_device_handle *h)
{
    if (!h)
        return;
    handle_op(h, FP_OP_CLOSE, 0);
    libusb_unref_device(h->dev);
    free(h);
}

libusb_device_handle *LIBUSB_CALL libusb_open_device_with_vid_pid(libusb_context *ctx, uint16_t vendor_id,
                                                                  uint16_t product_id)
{
    libusb_device **list;
    libusb_device_handle *h = NULL;
    ssize_t n = libusb_get_device_list(ctx, &list);

    for (ssize_t i = 0; i < n && !h; i++) {
        struct libusb_device_descriptor d;
        if (!libusb_get_device_descriptor(list[i], &d) && d.idVendor == vendor_id && d.idProduct == product_id &&
            libusb_open(list[i], &h))
            h = NULL;
    }
    if (n >= 0)
        libusb_free_device_list(list, 1);
    return h;
}

libusb_device *LIBUSB_CALL libusb_get_device(libusb_device_handle *dev_handle)
{
    return dev_handle->dev;
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *dev_handle, int interface_number)
{
    return handle_op(dev_handle, FP_OP_CLAIM, (uint16_t)interface_number);
}

int LIBUSB_CALL libusb_release_interface(libusb_device_handle *dev_handle, int interface_number)
{
    return handle_op(dev_handle, FP_OP_RELEASE, (uint16_t)interface_number);
}

int LIBUSB_CALL libusb_reset_device(libusb_device_handle *dev_handle)
{
    return handle_op(dev_handle, FP_OP_RESET, 0); /* aborts outstanding transfers; no bus reset */
}

int LIBUSB_CALL libusb_get_configuration(libusb_device_handle *dev_handle, int *config)
{
    (void)dev_handle;
    *config = 1; /* the agent's backends run configuration 1 */
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_set_configuration(libusb_device_handle *dev_handle, int configuration)
{
    (void)dev_handle;
    return configuration == 1 ? LIBUSB_SUCCESS : LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL libusb_set_interface_alt_setting(libusb_device_handle *dev_handle, int interface_number,
                                                 int alternate_setting)
{
    (void)dev_handle, (void)interface_number;
    return alternate_setting == 0 ? LIBUSB_SUCCESS : LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL libusb_kernel_driver_active(libusb_device_handle *dev_handle, int interface_number)
{
    (void)dev_handle, (void)interface_number;
    return 0; /* no Linux driver ever binds a fast path device */
}

int LIBUSB_CALL libusb_detach_kernel_driver(libusb_device_handle *dev_handle, int interface_number)
{
    (void)dev_handle, (void)interface_number;
    return LIBUSB_ERROR_NOT_FOUND;
}

int LIBUSB_CALL libusb_attach_kernel_driver(libusb_device_handle *dev_handle, int interface_number)
{
    (void)dev_handle, (void)interface_number;
    return LIBUSB_ERROR_NOT_FOUND;
}

int LIBUSB_CALL libusb_set_auto_detach_kernel_driver(libusb_device_handle *dev_handle, int enable)
{
    (void)dev_handle, (void)enable;
    return LIBUSB_SUCCESS;
}

/* ---- transfers ---------------------------------------------------------------------------- */

struct libusb_transfer *LIBUSB_CALL libusb_alloc_transfer(int iso_packets)
{
    xfer_t *x;

    if (iso_packets < 0)
        return NULL;
    x = calloc(1, sizeof *x + (size_t)iso_packets * sizeof(struct libusb_iso_packet_descriptor));
    if (!x)
        return NULL;
    x->cls = -1;
    x->pub.num_iso_packets = iso_packets;
    return &x->pub;
}

void LIBUSB_CALL libusb_free_transfer(struct libusb_transfer *transfer)
{
    if (!transfer)
        return;
    if (transfer->flags & LIBUSB_TRANSFER_FREE_BUFFER)
        free(transfer->buffer);
    free(XFER(transfer));
}

int LIBUSB_CALL libusb_submit_transfer(struct libusb_transfer *t)
{
    xfer_t *x = XFER(t);
    int control = t->type == LIBUSB_TRANSFER_TYPE_CONTROL, kind, err;
    uint32_t len;
    fp_req_t r;

    if (!t->dev_handle)
        return LIBUSB_ERROR_INVALID_PARAM;
    if (!control && t->type != LIBUSB_TRANSFER_TYPE_BULK && t->type != LIBUSB_TRANSFER_TYPE_INTERRUPT)
        return LIBUSB_ERROR_NOT_SUPPORTED;
    if (control) {
        if (t->length < (int)LIBUSB_CONTROL_SETUP_SIZE || !t->buffer)
            return LIBUSB_ERROR_INVALID_PARAM;
        len = (uint32_t)(t->buffer[6] | t->buffer[7] << 8); /* wLength */
        if (len > (uint32_t)t->length - LIBUSB_CONTROL_SETUP_SIZE)
            return LIBUSB_ERROR_INVALID_PARAM;
    } else {
        if (t->length < 0 || (t->length && !t->buffer))
            return LIBUSB_ERROR_INVALID_PARAM;
        len = (uint32_t)t->length;
    }
    if (len > FP_MAX_TRANSFER)
        return LIBUSB_ERROR_INVALID_PARAM;
    if (__atomic_exchange_n(&x->in_flight, 1, __ATOMIC_ACQ_REL))
        return LIBUSB_ERROR_BUSY;

    memset(&r, 0, sizeof r);
    r.op = FP_OP_SUBMIT;
    r.handle = t->dev_handle->handle;
    r.type = t->type;
    r.length = len;
    r.timeout_ms = t->timeout;
    r.flags = (t->flags & LIBUSB_TRANSFER_SHORT_NOT_OK ? FP_SHORT_NOT_OK : 0) |
              (t->flags & LIBUSB_TRANSFER_ADD_ZERO_PACKET ? FP_ZERO_PACKET : 0);
    if (control) {
        memcpy(r.setup, t->buffer, sizeof r.setup);
        x->dir_in = (t->buffer[0] & LIBUSB_ENDPOINT_IN) != 0;
        r.endpoint = x->dir_in ? LIBUSB_ENDPOINT_IN : 0;
    } else {
        r.endpoint = t->endpoint;
        x->dir_in = (t->endpoint & LIBUSB_ENDPOINT_IN) != 0;
    }
    x->cls = -1;
    pthread_mutex_lock(&g.lock);
    err = len && arena_alloc(len, &x->data, &x->cls);
    pthread_mutex_unlock(&g.lock);
    if (err) {
        __atomic_store_n(&x->in_flight, 0, __ATOMIC_RELEASE);
        return LIBUSB_ERROR_NO_MEM;
    }
    if (len) {
        r.data = x->data;
        if (!x->dir_in)
            memcpy(g.arena + x->data, t->buffer + (control ? LIBUSB_CONTROL_SETUP_SIZE : 0), len);
    }
    if (!(x->tag = r.tag = slot_alloc(SLOT_XFER, x)) || (err = fp_post(&r))) {
        if (x->tag)
            slot_take(x->tag, &kind);
        if (x->cls >= 0) {
            pthread_mutex_lock(&g.lock);
            arena_free(x->data, x->cls);
            pthread_mutex_unlock(&g.lock);
            x->cls = -1;
        }
        __atomic_store_n(&x->in_flight, 0, __ATOMIC_RELEASE);
        return x->tag ? err : LIBUSB_ERROR_NO_MEM;
    }
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_cancel_transfer(struct libusb_transfer *transfer)
{
    xfer_t *x = XFER(transfer);
    fp_req_t r;

    if (!__atomic_load_n(&x->in_flight, __ATOMIC_ACQUIRE))
        return LIBUSB_ERROR_NOT_FOUND;
    memset(&r, 0, sizeof r);
    r.op = FP_OP_CANCEL;
    r.tag = x->tag;
    return fp_post(&r) ? LIBUSB_ERROR_NOT_FOUND : LIBUSB_SUCCESS; /* completes as LIBUSB_TRANSFER_CANCELLED */
}

static uint64_t tv_ns(const struct timeval *tv) /* an event-handling timeout; none: 60 s */
{
    return tv ? (uint64_t)tv->tv_sec * 1000000000ull + (uint64_t)tv->tv_usec * 1000ull : 60000000000ull;
}

int LIBUSB_CALL libusb_handle_events_timeout_completed(libusb_context *ctx, struct timeval *tv, int *completed)
{
    uint64_t now = now_ns(), deadline = now + tv_ns(tv);

    (void)ctx;
    if (completed && __atomic_load_n(completed, __ATOMIC_ACQUIRE))
        return LIBUSB_SUCCESS;
    if (!events_trylock()) {
        await_round(deadline - now); /* another thread handles events */
        return LIBUSB_SUCCESS;
    }
    if (g.dead || !g.base) { /* nothing will ever complete: do not let event loops spin */
        events_unlock();
        idle_wait(deadline);
        return LIBUSB_SUCCESS;
    }
    handle_events(deadline, completed);
    events_unlock();
    round_done();
    return LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_handle_events_timeout(libusb_context *ctx, struct timeval *tv)
{
    return libusb_handle_events_timeout_completed(ctx, tv, NULL);
}

int LIBUSB_CALL libusb_handle_events_completed(libusb_context *ctx, int *completed)
{
    struct timeval tv = {60, 0};
    return libusb_handle_events_timeout_completed(ctx, &tv, completed);
}

int LIBUSB_CALL libusb_handle_events(libusb_context *ctx)
{
    return libusb_handle_events_completed(ctx, NULL);
}

int LIBUSB_CALL libusb_get_next_timeout(libusb_context *ctx, struct timeval *tv)
{
    (void)ctx, (void)tv;
    return 0; /* the agent runs transfer timeouts */
}

void LIBUSB_CALL libusb_interrupt_event_handler(libusb_context *ctx)
{
    (void)ctx;
    __atomic_store_n(&g.interrupted, 1, __ATOMIC_RELEASE);
    if (g.wake_fd >= 0)
        eventfd_write(g.wake_fd, 1);
}

/* The lower-level event API maps onto the library's own locks: ev_lock is
 * libusb's event lock, wait_lock and ev_cond its event waiters lock and
 * condition. */
int LIBUSB_CALL libusb_try_lock_events(libusb_context *ctx)
{
    (void)ctx;
    return events_trylock() ? 0 : 1;
}

void LIBUSB_CALL libusb_lock_events(libusb_context *ctx)
{
    (void)ctx;
    events_lock();
}

void LIBUSB_CALL libusb_unlock_events(libusb_context *ctx)
{
    (void)ctx;
    events_unlock();
    round_done();
}

int LIBUSB_CALL libusb_event_handling_ok(libusb_context *ctx)
{
    (void)ctx;
    return 1;
}

int LIBUSB_CALL libusb_event_handler_active(libusb_context *ctx)
{
    (void)ctx;
    return __atomic_load_n(&g.ev_lock, __ATOMIC_ACQUIRE); /* a look: a trylock would turn other threads away */
}

void LIBUSB_CALL libusb_lock_event_waiters(libusb_context *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g.wait_lock);
}

void LIBUSB_CALL libusb_unlock_event_waiters(libusb_context *ctx)
{
    (void)ctx;
    pthread_mutex_unlock(&g.wait_lock);
}

int LIBUSB_CALL libusb_wait_for_event(libusb_context *ctx, struct timeval *tv)
{
    struct timespec ts;

    (void)ctx;
    if (!tv) {
        pthread_cond_wait(&g.ev_cond, &g.wait_lock);
        return 0;
    }
    ts = realtime_in(tv_ns(tv));
    return pthread_cond_timedwait(&g.ev_cond, &g.wait_lock, &ts) == ETIMEDOUT;
}

int LIBUSB_CALL libusb_handle_events_locked(libusb_context *ctx, struct timeval *tv)
{
    uint64_t deadline = now_ns() + tv_ns(tv);

    (void)ctx;
    if (g.dead || !g.base)
        idle_wait(deadline);
    else
        handle_events(deadline, NULL);
    return LIBUSB_SUCCESS;
}

/* No poll-fd integration: completions arrive through shared memory, which no
 * file descriptor reports. Callers fall back to calling libusb_handle_events*(). */
const struct libusb_pollfd **LIBUSB_CALL libusb_get_pollfds(libusb_context *ctx)
{
    (void)ctx;
    return NULL;
}

void LIBUSB_CALL libusb_free_pollfds(const struct libusb_pollfd **pollfds)
{
    free((void *)pollfds);
}

void LIBUSB_CALL libusb_set_pollfd_notifiers(libusb_context *ctx, libusb_pollfd_added_cb added_cb,
                                             libusb_pollfd_removed_cb removed_cb, void *user_data)
{
    (void)ctx, (void)added_cb, (void)removed_cb, (void)user_data;
}

int LIBUSB_CALL libusb_pollfds_handle_timeouts(libusb_context *ctx)
{
    (void)ctx;
    return 0;
}

/* ---- synchronous transfers --------------------------------------------------------------------- */

static void LIBUSB_CALL sync_done(struct libusb_transfer *t)
{
    __atomic_store_n((int *)t->user_data, 1, __ATOMIC_RELEASE);
}

/* Submit t, wait for it and turn its status into a libusb error code. */
static int run_sync(struct libusb_transfer *t)
{
    int done = 0, r;

    t->user_data = &done;
    t->callback = sync_done;
    if ((r = libusb_submit_transfer(t)))
        return r;
    wait_done(&done);
    switch (t->status) {
    case LIBUSB_TRANSFER_COMPLETED: return 0;
    case LIBUSB_TRANSFER_TIMED_OUT: return LIBUSB_ERROR_TIMEOUT;
    case LIBUSB_TRANSFER_STALL: return LIBUSB_ERROR_PIPE;
    case LIBUSB_TRANSFER_NO_DEVICE: return LIBUSB_ERROR_NO_DEVICE;
    case LIBUSB_TRANSFER_OVERFLOW: return LIBUSB_ERROR_OVERFLOW;
    default: return LIBUSB_ERROR_IO;
    }
}

int LIBUSB_CALL libusb_control_transfer(libusb_device_handle *dev_handle, uint8_t request_type, uint8_t bRequest,
                                        uint16_t wValue, uint16_t wIndex, unsigned char *data, uint16_t wLength,
                                        unsigned int timeout)
{
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    unsigned char *buf = malloc(LIBUSB_CONTROL_SETUP_SIZE + (size_t)wLength);
    int r;

    if (!t || !buf) {
        libusb_free_transfer(t);
        free(buf);
        return LIBUSB_ERROR_NO_MEM;
    }
    libusb_fill_control_setup(buf, request_type, bRequest, wValue, wIndex, wLength);
    if (!(request_type & LIBUSB_ENDPOINT_IN) && wLength)
        memcpy(buf + LIBUSB_CONTROL_SETUP_SIZE, data, wLength);
    libusb_fill_control_transfer(t, dev_handle, buf, NULL, NULL, timeout);
    r = run_sync(t);
    if (!r) {
        if ((request_type & LIBUSB_ENDPOINT_IN) && t->actual_length)
            memcpy(data, buf + LIBUSB_CONTROL_SETUP_SIZE, (size_t)t->actual_length);
        r = t->actual_length;
    }
    libusb_free_transfer(t);
    free(buf);
    return r;
}

static int sync_pipe(libusb_device_handle *dev_handle, unsigned char endpoint, unsigned char *data, int length,
                     int *actual_length, unsigned int timeout, unsigned char type)
{
    struct libusb_transfer *t = libusb_alloc_transfer(0);
    int r;

    if (!t)
        return LIBUSB_ERROR_NO_MEM;
    libusb_fill_bulk_transfer(t, dev_handle, endpoint, data, length, NULL, NULL, timeout);
    t->type = type;
    r = run_sync(t);
    if (actual_length) /* also after a timeout: data that did arrive counts */
        *actual_length = t->actual_length;
    libusb_free_transfer(t);
    return r;
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle *dev_handle, unsigned char endpoint, unsigned char *data,
                                     int length, int *actual_length, unsigned int timeout)
{
    return sync_pipe(dev_handle, endpoint, data, length, actual_length, timeout, LIBUSB_TRANSFER_TYPE_BULK);
}

int LIBUSB_CALL libusb_interrupt_transfer(libusb_device_handle *dev_handle, unsigned char endpoint,
                                          unsigned char *data, int length, int *actual_length, unsigned int timeout)
{
    return sync_pipe(dev_handle, endpoint, data, length, actual_length, timeout, LIBUSB_TRANSFER_TYPE_INTERRUPT);
}

int LIBUSB_CALL libusb_clear_halt(libusb_device_handle *dev_handle, unsigned char endpoint)
{
    int r = libusb_control_transfer(dev_handle, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_STANDARD |
                                                    LIBUSB_RECIPIENT_ENDPOINT,
                                    LIBUSB_REQUEST_CLEAR_FEATURE, 0 /* ENDPOINT_HALT */, endpoint, NULL, 0, 1000);
    return r < 0 ? r : LIBUSB_SUCCESS;
}

int LIBUSB_CALL libusb_get_string_descriptor_ascii(libusb_device_handle *dev_handle, uint8_t desc_index,
                                                   unsigned char *data, int length)
{
    unsigned char buf[255];
    int r, n = 0;
    uint16_t langid;

    if (!desc_index || length < 1)
        return LIBUSB_ERROR_INVALID_PARAM;
    r = libusb_get_string_descriptor(dev_handle, 0, 0, buf, sizeof buf); /* the first language */
    if (r < 0)
        return r;
    if (r < 4)
        return LIBUSB_ERROR_IO;
    langid = (uint16_t)(buf[2] | buf[3] << 8);
    r = libusb_get_string_descriptor(dev_handle, desc_index, langid, buf, sizeof buf);
    if (r < 0)
        return r;
    if (r < 2 || buf[1] != LIBUSB_DT_STRING || buf[0] > r)
        return LIBUSB_ERROR_IO;
    for (int i = 2; i + 1 < buf[0] && n < length - 1; i += 2) /* UTF-16LE: ASCII stays, the rest becomes '?' */
        data[n++] = buf[i + 1] || (buf[i] & 0x80) ? '?' : buf[i];
    data[n] = 0;
    return n;
}

/* ---- not available on the fast path ------------------------------------------------------ */

/* These fail the way libusb fails where a platform lacks the feature, so
 * that programs which link them still load and run. */

int LIBUSB_CALL libusb_hotplug_register_callback(libusb_context *ctx, int events, int flags, int vendor_id,
                                                 int product_id, int dev_class, libusb_hotplug_callback_fn cb_fn,
                                                 void *user_data, libusb_hotplug_callback_handle *callback_handle)
{
    (void)ctx, (void)events, (void)flags, (void)vendor_id, (void)product_id, (void)dev_class, (void)cb_fn;
    (void)user_data, (void)callback_handle;
    return LIBUSB_ERROR_NOT_SUPPORTED; /* libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG) is 0 */
}

void LIBUSB_CALL libusb_hotplug_deregister_callback(libusb_context *ctx, libusb_hotplug_callback_handle callback_handle)
{
    (void)ctx, (void)callback_handle;
}

void *LIBUSB_CALL libusb_hotplug_get_user_data(libusb_context *ctx, libusb_hotplug_callback_handle callback_handle)
{
    (void)ctx, (void)callback_handle;
    return NULL;
}

int LIBUSB_CALL libusb_alloc_streams(libusb_device_handle *dev_handle, uint32_t num_streams, unsigned char *endpoints,
                                     int num_endpoints)
{
    (void)dev_handle, (void)num_streams, (void)endpoints, (void)num_endpoints;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL libusb_free_streams(libusb_device_handle *dev_handle, unsigned char *endpoints, int num_endpoints)
{
    (void)dev_handle, (void)endpoints, (void)num_endpoints;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_transfer_set_stream_id(struct libusb_transfer *transfer, uint32_t stream_id)
{
    (void)transfer, (void)stream_id;
}

uint32_t LIBUSB_CALL libusb_transfer_get_stream_id(struct libusb_transfer *transfer)
{
    (void)transfer;
    return 0;
}

unsigned char *LIBUSB_CALL libusb_dev_mem_alloc(libusb_device_handle *dev_handle, size_t length)
{
    (void)dev_handle, (void)length;
    return NULL; /* callers fall back to their own buffers */
}

int LIBUSB_CALL libusb_dev_mem_free(libusb_device_handle *dev_handle, unsigned char *buffer, size_t length)
{
    (void)dev_handle, (void)buffer, (void)length;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL libusb_wrap_sys_device(libusb_context *ctx, intptr_t sys_dev, libusb_device_handle **dev_handle)
{
    (void)ctx, (void)sys_dev, (void)dev_handle;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

int LIBUSB_CALL libusb_get_bos_descriptor(libusb_device_handle *dev_handle, struct libusb_bos_descriptor **bos)
{
    (void)dev_handle, (void)bos;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_bos_descriptor(struct libusb_bos_descriptor *bos)
{
    free(bos);
}

/* Parsers of BOS capabilities, which libusb_get_bos_descriptor() never returns here. */
int LIBUSB_CALL libusb_get_usb_2_0_extension_descriptor(
    libusb_context *ctx, struct libusb_bos_dev_capability_descriptor *dev_cap,
    struct libusb_usb_2_0_extension_descriptor **usb_2_0_extension)
{
    (void)ctx, (void)dev_cap, (void)usb_2_0_extension;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_usb_2_0_extension_descriptor(struct libusb_usb_2_0_extension_descriptor *usb_2_0_extension)
{
    free(usb_2_0_extension);
}

int LIBUSB_CALL libusb_get_ss_usb_device_capability_descriptor(
    libusb_context *ctx, struct libusb_bos_dev_capability_descriptor *dev_cap,
    struct libusb_ss_usb_device_capability_descriptor **ss_usb_device_cap)
{
    (void)ctx, (void)dev_cap, (void)ss_usb_device_cap;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_ss_usb_device_capability_descriptor(
    struct libusb_ss_usb_device_capability_descriptor *ss_usb_device_cap)
{
    free(ss_usb_device_cap);
}

int LIBUSB_CALL libusb_get_ssplus_usb_device_capability_descriptor(
    libusb_context *ctx, struct libusb_bos_dev_capability_descriptor *dev_cap,
    struct libusb_ssplus_usb_device_capability_descriptor **ssplus_usb_device_cap)
{
    (void)ctx, (void)dev_cap, (void)ssplus_usb_device_cap;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_ssplus_usb_device_capability_descriptor(
    struct libusb_ssplus_usb_device_capability_descriptor *ssplus_usb_device_cap)
{
    free(ssplus_usb_device_cap);
}

int LIBUSB_CALL libusb_get_container_id_descriptor(libusb_context *ctx,
                                                   struct libusb_bos_dev_capability_descriptor *dev_cap,
                                                   struct libusb_container_id_descriptor **container_id)
{
    (void)ctx, (void)dev_cap, (void)container_id;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_container_id_descriptor(struct libusb_container_id_descriptor *container_id)
{
    free(container_id);
}

int LIBUSB_CALL libusb_get_platform_descriptor(libusb_context *ctx,
                                               struct libusb_bos_dev_capability_descriptor *dev_cap,
                                               struct libusb_platform_descriptor **platform_descriptor)
{
    (void)ctx, (void)dev_cap, (void)platform_descriptor;
    return LIBUSB_ERROR_NOT_SUPPORTED;
}

void LIBUSB_CALL libusb_free_platform_descriptor(struct libusb_platform_descriptor *platform_descriptor)
{
    free(platform_descriptor);
}

int LIBUSB_CALL libusb_setlocale(const char *locale)
{
    (void)locale;
    return LIBUSB_SUCCESS; /* messages are English only */
}

void LIBUSB_CALL libusb_set_log_cb(libusb_context *ctx, libusb_log_cb cb, int mode)
{
    (void)ctx, (void)cb, (void)mode; /* the library logs nothing through libusb */
}
