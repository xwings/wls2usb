/*
 * fastusb: a drop-in libusb-1.0.so.0 for WSL that runs libusb calls on the
 * Windows agent through shared memory (the wsl2usb fast path, see
 * common/fastpath_proto.h) instead of through usbfs and USB/IP:
 *
 *   sudo linux/wsl2usb fastpath                           # once per boot
 *   LD_LIBRARY_PATH=<repo>/linux/fastpath uhd_usrp_probe --args type=b200
 *
 * It covers what UHD 4.8 calls plus the common helpers around it.
 * Isochronous and bulk-stream transfers, hotplug, poll-fd integration and
 * configuration descriptors are not available.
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
#include <linux/vm_sockets.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SHM_DIR "/mnt/wsl2usb-shm" /* where `wsl2usb fastpath` mounts WSLg's share; WSL2USB_SHM_DIR overrides */
#define CLS_MIN 10                 /* arena blocks are 1 KiB ... */
#define CLS_MAX 25                 /* ... to 32 MiB (FP_MAX_TRANSFER) */
#define WAIT_SLICE_NS 10000000ull  /* a synchronous call handles events in 10 ms slices */
#define POST_WAIT_NS 5000000000ull /* longest wait for room in the request ring */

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
    pthread_mutex_t ev_lock;   /* held by the thread handling events */
    uint64_t cpl_tail;         /* ev_lock */
    pthread_mutex_t wait_lock; /* with ev_cond: an event round finished */
    pthread_cond_t ev_cond;
    pthread_mutex_t list_lock; /* the section's device table */
} g = {
    .init_lock = PTHREAD_MUTEX_INITIALIZER,
    .conn = -1,
    .shm = -1,
    .req_lock = PTHREAD_MUTEX_INITIALIZER,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .ev_lock = PTHREAD_MUTEX_INITIALIZER,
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

static int fp_connect(void)
{
    struct sockaddr_vm a = {.svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_HOST, .svm_port = WSL2USB_VSOCK_PORT};
    struct op_common req = {htons(USBIP_VERSION), htons(OP_REQ_FASTPATH), 0}, rep;
    const char *dir = getenv("WSL2USB_SHM_DIR");
    fp_hello_t hello;
    uint64_t rnd;
    char path[512];

    if (!dir || !*dir)
        dir = SHM_DIR;
    if (getrandom(&rnd, sizeof rnd, 0) != sizeof rnd)
        rnd = now_ns() ^ (uint64_t)getpid() << 32;
    memset(&hello, 0, sizeof hello);
    snprintf(hello.name, sizeof hello.name, "w2ufp-%d-%016llx", (int)getpid(), (unsigned long long)rnd);
    hello.size = FP_SECTION_SIZE;
    snprintf(path, sizeof path, "%s/%s", dir, hello.name);
    g.shm = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (g.shm < 0 || fallocate(g.shm, 0, 0, FP_SECTION_SIZE)) { /* sections take their size from fallocate */
        warn("cannot create %s: %s (mount WSLg's share with `sudo wsl2usb fastpath`)", path, strerror(errno));
        fp_disconnect();
        return -1;
    }
    g.base = mmap(NULL, FP_SECTION_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g.shm, 0);
    if (g.base == MAP_FAILED) {
        g.base = NULL;
        warn("cannot map %s: %s", path, strerror(errno));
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
    if (g.conn < 0 || connect(g.conn, (struct sockaddr *)&a, sizeof a)) {
        warn("cannot reach wsl2usb-agent on vsock port %u: %s", WSL2USB_VSOCK_PORT, strerror(errno));
        fp_disconnect();
        return -1;
    }
    if (send_all(&req, sizeof req) || send_all(&hello, sizeof hello) || recv_all(&rep, sizeof rep) ||
        ntohs(rep.code) != OP_REP_FASTPATH || rep.status) {
        warn("the agent refused the fast path (too old, or it cannot open the section; see its log)");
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

/* Sleep until the agent writes a wake-up byte, `deadline`, or 100 ms. ev_lock. */
static void sleep_for_completions(uint64_t deadline)
{
    struct pollfd p = {g.conn, POLLIN, 0};
    uint64_t now = now_ns();
    int ms = deadline <= now ? 0 : (int)((deadline - now + 999999) / 1000000);

    fp_store(&g.ctl->cli_sleeping.v, 1);
    fp_fence();
    if (fp_load(&g.ctl->cpl_head.v) == g.cpl_tail && poll(&p, 1, ms < 100 ? ms : 100) > 0) {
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
        if ((done && __atomic_load_n(done, __ATOMIC_ACQUIRE)) || g.dead || now_ns() >= deadline)
            return;
        if (now_ns() - busy < FP_SPIN_NS) {
            fp_relax();
            continue;
        }
        sleep_for_completions(deadline);
        busy = now_ns();
    }
}

static void round_done(void)
{
    pthread_mutex_lock(&g.wait_lock);
    pthread_cond_broadcast(&g.ev_cond);
    pthread_mutex_unlock(&g.wait_lock);
}

static void await_round(uint64_t ns) /* another thread handles events: wait for its round */
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    ts.tv_nsec += (long)(ns % 1000000000ull);
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&g.wait_lock);
    pthread_cond_timedwait(&g.ev_cond, &g.wait_lock, &ts);
    pthread_mutex_unlock(&g.wait_lock);
}

/* Wait for *done, handling events whenever no other thread does. */
static void wait_done(int *done)
{
    while (!__atomic_load_n(done, __ATOMIC_ACQUIRE)) {
        if (!pthread_mutex_trylock(&g.ev_lock)) {
            handle_events(now_ns() + WAIT_SLICE_NS, done);
            pthread_mutex_unlock(&g.ev_lock);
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
    if (g.dead)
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
    if (!g.users && fp_connect())
        r = LIBUSB_ERROR_OTHER;
    else if (ctx && !(*ctx = calloc(1, sizeof **ctx)))
        r = LIBUSB_ERROR_NO_MEM;
    else
        g.users++;
    if (r && !g.users && g.conn >= 0)
        fp_disconnect();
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
    if (g.users && !--g.users)
        fp_disconnect();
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

ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    libusb_device **devs;
    fp_req_t r;
    waiter_t w;
    int n, st;

    (void)ctx;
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
        if (!(devs[i] = calloc(1, sizeof **devs))) {
            pthread_mutex_unlock(&g.list_lock);
            libusb_free_device_list(devs, 1);
            return LIBUSB_ERROR_NO_MEM;
        }
        devs[i]->refs = 1;
        memcpy(&devs[i]->info, &g.devs[i], sizeof devs[i]->info);
        devs[i]->info.busid[sizeof devs[i]->info.busid - 1] = 0;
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

int LIBUSB_CALL libusb_handle_events_timeout_completed(libusb_context *ctx, struct timeval *tv, int *completed)
{
    uint64_t now = now_ns(), deadline;

    (void)ctx;
    deadline = now + (tv ? (uint64_t)tv->tv_sec * 1000000000ull + (uint64_t)tv->tv_usec * 1000ull : 60000000000ull);
    if (completed && __atomic_load_n(completed, __ATOMIC_ACQUIRE))
        return LIBUSB_SUCCESS;
    if (pthread_mutex_trylock(&g.ev_lock)) {
        await_round(deadline - now); /* another thread handles events */
        return LIBUSB_SUCCESS;
    }
    if (g.dead) { /* nothing will ever complete: do not let event loops spin */
        pthread_mutex_unlock(&g.ev_lock);
        usleep((useconds_t)((deadline - now) / 1000 < 100000 ? (deadline - now) / 1000 : 100000));
        return LIBUSB_SUCCESS;
    }
    handle_events(deadline, completed);
    pthread_mutex_unlock(&g.ev_lock);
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
