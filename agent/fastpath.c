/*
 * Fast path server: serves the libusb calls of linux/fastusb.c through a
 * shared section (common/fastpath_proto.h) instead of USB/IP. One thread per
 * client, its connection thread: it polls the request ring while busy and
 * sleeps on the client's vsock connection when idle. Devices are opened
 * through the allowlist, either on Windows' own WinUSB driver (no capture) or
 * the emulated one; transfers become URBs for the device backends, and their
 * completions go to the completion ring. The client is the less trusted side:
 * requests are copied out of the section before they are checked, and the
 * indices the agent owns are never read back.
 */
#include "core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FP_MAX_OPEN 16           /* devices one client may have open */
#define FP_DRAIN_MS 15000        /* longest wait for a device's transfers at close */
#define FP_IDLE_MS 100           /* longest sleep while idle */
#define FP_CONN_CHECK_US 10000   /* how often a busy session looks at its connection */
#define FP_FULL_US 1000000       /* longest wait for room in the completion ring */
#define FP_NAME_CHARS "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"

typedef struct fp_xfer fp_xfer_t;

typedef struct {
    device_t *dev;          /* NULL: free handle */
    volatile LONG inflight; /* URBs not completed yet */
    volatile LONG gone;     /* a transfer found the device missing */
} fp_handle_t;

struct fp_xfer {
    urb_t urb;               /* first member: backends hand back &urb */
    fp_session_t *fs;
    fp_handle_t *h;
    uint64_t tag;
    uint8_t *data;           /* the transfer's buffer in the arena */
    uint64_t deadline;       /* now_us() value; 0: no timeout */
    volatile LONG timed_out; /* cancelled because the deadline passed */
    fp_xfer_t *prev, *next;  /* in flight */
};

struct fp_session {
    SOCKET conn;
    HANDLE section;
    uint8_t *base;
    fp_ctl_t *ctl;
    fp_req_t *reqs;
    fp_cpl_t *cpls;
    fp_dev_t *devs;
    uint8_t *arena;
    uint64_t req_tail, cpl_head; /* the agent's indices: written to the section, never read back */
    CRITICAL_SECTION xfer_lock;  /* inflight, ndeadlines */
    CRITICAL_SECTION cpl_lock;   /* completion ring */
    fp_xfer_t *inflight;
    int ninflight;               /* at most FP_CPLS, as the protocol promises */
    int ndeadlines;              /* transfers in flight with a timeout */
    uint64_t next_expiry_check;
    uint32_t seqnum;
    volatile LONG broken;        /* the client went away or broke the protocol */
    fp_handle_t handles[FP_MAX_OPEN];
};

static uint64_t now_us(void)
{
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;

    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart / freq.QuadPart * 1000000 + t.QuadPart % freq.QuadPart * 1000000 / freq.QuadPart);
}

static void fp_break(fp_session_t *fs, const char *why)
{
    if (!InterlockedExchange(&fs->broken, 1) && why)
        LOG("fast path: %s, ending session", why);
}

/* ---- completions ------------------------------------------------------------------- */

/* Post a completion; wake the client if it sleeps. Any thread. */
static void fp_complete(fp_session_t *fs, uint64_t tag, int32_t status, uint32_t actual, uint64_t value)
{
    fp_cpl_t c = {tag, status, actual, value, 0};
    uint64_t start = 0;
    int full;

    EnterCriticalSection(&fs->cpl_lock);
    /* never full while the client respects FP_CPLS outstanding requests */
    while ((full = fs->cpl_head - fp_load(&fs->ctl->cpl_tail.v) >= FP_CPLS) && !fs->broken) {
        if (!start)
            start = now_us();
        else if (now_us() - start > FP_FULL_US)
            fp_break(fs, "the client stopped taking completions");
        fp_relax();
    }
    if (!full) {
        memcpy(&fs->cpls[fs->cpl_head % FP_CPLS], &c, sizeof c);
        fp_store(&fs->ctl->cpl_head.v, ++fs->cpl_head);
    }
    LeaveCriticalSection(&fs->cpl_lock);
    fp_fence();
    if (fp_load(&fs->ctl->cli_sleeping.v))
        send(fs->conn, "w", 1, 0); /* non-blocking: a full buffer already holds a wake-up */
}

/* urb->owner_complete: a backend finished a transfer. Any thread. */
static void fp_urb_done(urb_t *u)
{
    fp_xfer_t *x = (fp_xfer_t *)u;
    fp_session_t *fs = x->fs;
    fp_handle_t *h = x->h;
    uint32_t actual = u->actual_length < u->length ? u->actual_length : u->length;
    int32_t st;

    switch (u->status) {
    case 0: st = FP_ST_COMPLETED; break;
    case -LNX_ECONNRESET: st = x->timed_out ? FP_ST_TIMED_OUT : FP_ST_CANCELLED; break;
    case -LNX_EPIPE: st = FP_ST_STALL; break;
    case -LNX_EOVERFLOW: st = FP_ST_OVERFLOW; break;
    case -LNX_ETIME: st = FP_ST_TIMED_OUT; break;
    case -LNX_ENODEV:
    case -LNX_ESHUTDOWN:
        st = FP_ST_NO_DEVICE;
        InterlockedExchange(&h->gone, 1);
        break;
    default: st = FP_ST_ERROR; break;
    }
    if (u->dir_in && actual && u->buf && u->buf != x->data)
        memcpy(x->data, u->buf, actual); /* the backend answered from a buffer of its own */
    if (u->buf_alloc)
        free(u->buf_alloc);
    else if (u->buf_owned)
        free(u->buf);

    EnterCriticalSection(&fs->xfer_lock);
    if (x->prev)
        x->prev->next = x->next;
    else
        fs->inflight = x->next;
    if (x->next)
        x->next->prev = x->prev;
    fs->ninflight--;
    if (x->deadline)
        fs->ndeadlines--;
    LeaveCriticalSection(&fs->xfer_lock);

    fp_complete(fs, x->tag, st, actual, 0);
    free(x);
    InterlockedDecrement(&h->inflight); /* last: fp_drain() may close the device right after */
}

/* ---- requests ---------------------------------------------------------------------- */

static fp_handle_t *fp_handle(fp_session_t *fs, uint32_t id)
{
    return id >= 1 && id <= FP_MAX_OPEN && fs->handles[id - 1].dev ? &fs->handles[id - 1] : NULL;
}

_Static_assert(sizeof(((device_t *)0)->cfg_desc) <= FP_CFG_SIZE, "configuration descriptor room");

/* Device table entry i and its configuration descriptor. */
static void fp_describe(fp_session_t *fs, int i, const device_t *d)
{
    fp_dev_t e;

    memset(&e, 0, sizeof e);
    snprintf(e.busid, sizeof e.busid, "%s", d->info.busid);
    e.bus = (uint8_t)d->info.busnum;
    e.port = (uint8_t)d->info.devnum;
    switch (d->info.speed) {
    case USBIP_SPEED_LOW: e.speed = 1; break;
    case USBIP_SPEED_FULL: e.speed = 2; break;
    case USBIP_SPEED_HIGH: e.speed = 3; break;
    case USBIP_SPEED_SUPER: e.speed = 4; break;
    }
    e.config = (uint8_t)d->info.bConfigurationValue;
    memcpy(e.desc, d->dev_desc, sizeof e.desc);
    e.cfg_len = d->cfg_len;
    memcpy(fs->base + FP_CFG_OFF + (size_t)i * FP_CFG_SIZE, d->cfg_desc, d->cfg_len);
    memcpy(&fs->devs[i], &e, sizeof e);
}

/* The allowed devices, into the section's device table. */
static int32_t fp_list(fp_session_t *fs, uint64_t *count)
{
    device_t *found[AGENT_MAX_DEVICES], *emu = agent_emulated();
    int nfound = vbox_list(found, AGENT_MAX_DEVICES), n = 0;

    if (emu && agent_allowed(emu))
        fp_describe(fs, n++, emu);
    for (int i = 0; i < nfound; i++) {
        if (n < FP_MAX_DEVICES && agent_allowed(found[i]))
            fp_describe(fs, n++, found[i]);
        vbox_device_free(found[i]);
    }
    *count = (uint64_t)n;
    return 0;
}

static int32_t fp_open(fp_session_t *fs, const char *busid_field, uint64_t *handle)
{
    char busid[17];
    device_t *emu = agent_emulated(), *d;
    int i, st;

    memcpy(busid, busid_field, 16);
    busid[16] = 0;
    for (i = 0; i < FP_MAX_OPEN && fs->handles[i].dev; i++)
        ;
    if (i == FP_MAX_OPEN)
        return FP_ERR_NO_MEM;
    if (emu && !strcmp(busid, emu->info.busid)) {
        d = emu;
    } else {
        device_t *listed = vbox_device_create(busid);
        if (!listed)
            return FP_ERR_NO_DEVICE;
        d = winusb_device_create(listed);
        vbox_device_free(listed);
        if (!d) {
            LOG("fast path: %s does not use Windows' WinUSB driver; attach it over USB/IP instead", busid);
            return FP_ERR_NOT_SUPPORTED;
        }
    }
    st = agent_attach_begin(d, fs->conn, 1);
    if (st != ST_OK) {
        LOG("fast path: open %s refused: %s", busid, st == ST_NA ? "not in the allowlist" : "attached already");
    } else {
        d->conn = fs->conn;
        if ((st = d->ops->open(d)) != ST_OK)
            agent_attach_end(busid);
    }
    if (st != ST_OK) {
        if (d != emu)
            d->ops->close(d); /* the WinUSB backend frees an unopened device too */
        return st == ST_NA ? FP_ERR_ACCESS : st == ST_DEV_BUSY ? FP_ERR_BUSY : FP_ERR_IO;
    }
    fs->handles[i].dev = d;
    fs->handles[i].inflight = 0;
    fs->handles[i].gone = 0;
    *handle = (uint64_t)i + 1;
    LOG("fast path: opened %s (%04x:%04x)", busid, d->info.idVendor, d->info.idProduct);
    return 0;
}

/* Abort a device's transfers and wait for them; 0 if one never finished. */
static int fp_drain(fp_handle_t *h)
{
    h->dev->ops->detach(h->dev);
    for (int ms = 0; h->inflight > 0; ms++) {
        if (ms == FP_DRAIN_MS)
            return 0;
        Sleep(1);
    }
    return 1;
}

/* Close a device; 0 (logged, device left open) if its transfers never finished. */
static int fp_release(fp_handle_t *h)
{
    device_t *d = h->dev;
    char busid[32];

    snprintf(busid, sizeof busid, "%s", d->info.busid);
    if (!fp_drain(h)) {
        LOG("fast path: %s: transfers did not finish, leaving it open", busid);
        return 0;
    }
    d->ops->close(d); /* frees a WinUSB device; the emulated one lives on */
    agent_attach_end(busid);
    h->dev = NULL;
    LOG("fast path: closed %s", busid);
    return 1;
}

static void fp_submit(fp_session_t *fs, const fp_req_t *r)
{
    fp_handle_t *h = fp_handle(fs, r->handle);
    int control = r->type == FP_XFER_CONTROL;
    fp_xfer_t *x;

    if (!h || h->gone) {
        fp_complete(fs, r->tag, FP_ST_NO_DEVICE, 0, 0);
        return;
    }
    if (fs->ninflight >= FP_CPLS) { /* only fp_submit adds: no race with the completions */
        fp_break(fs, "the client exceeded the transfers it may have in flight");
        return;
    }
    if ((!control && r->type != FP_XFER_BULK && r->type != FP_XFER_INTERRUPT) || r->length > FP_MAX_TRANSFER ||
        r->data > FP_ARENA_SIZE || r->length > FP_ARENA_SIZE - r->data ||
        (control ? (r->endpoint & 0x7F) != 0 || (uint32_t)(r->setup[6] | r->setup[7] << 8) != r->length
                 : (r->endpoint & 0x7F) == 0 || (r->endpoint & 0x70) != 0) ||
        !(x = calloc(1, sizeof *x))) {
        fp_complete(fs, r->tag, FP_ST_ERROR, 0, 0);
        return;
    }
    x->fs = fs;
    x->h = h;
    x->tag = r->tag;
    x->data = fs->arena + r->data;
    x->deadline = r->timeout_ms ? now_us() + (uint64_t)r->timeout_ms * 1000 : 0;
    x->urb.seqnum = ++fs->seqnum;
    x->urb.ep = r->endpoint & 0x0F;
    x->urb.dir_in = control ? (r->setup[0] & 0x80) != 0 : (r->endpoint & 0x80) != 0;
    x->urb.flags = (r->flags & FP_SHORT_NOT_OK ? URB_SHORT_NOT_OK : 0) | (r->flags & FP_ZERO_PACKET ? URB_ZERO_PACKET : 0);
    x->urb.length = r->length;
    x->urb.interval = r->type == FP_XFER_INTERRUPT; /* backends tell interrupt from bulk by a nonzero interval */
    memcpy(x->urb.setup, r->setup, sizeof x->urb.setup);
    x->urb.buf = r->length ? x->data : NULL;
    x->urb.owner_complete = fp_urb_done;

    EnterCriticalSection(&fs->xfer_lock);
    x->next = fs->inflight;
    if (fs->inflight)
        fs->inflight->prev = x;
    fs->inflight = x;
    fs->ninflight++;
    if (x->deadline)
        fs->ndeadlines++;
    LeaveCriticalSection(&fs->xfer_lock);
    InterlockedIncrement(&h->inflight);
    h->dev->ops->submit(h->dev, &x->urb);
}

static void fp_cancel(fp_session_t *fs, uint64_t tag)
{
    device_t *dev = NULL;
    uint32_t ep = 0, seqnum = 0;
    int dir_in = 0;

    EnterCriticalSection(&fs->xfer_lock);
    for (fp_xfer_t *x = fs->inflight; x; x = x->next) {
        if (x->tag == tag) {
            dev = x->h->dev, ep = x->urb.ep, dir_in = x->urb.dir_in, seqnum = x->urb.seqnum;
            break;
        }
    }
    LeaveCriticalSection(&fs->xfer_lock);
    if (dev) /* only this thread closes devices, so dev stays valid */
        dev->ops->cancel(dev, ep, dir_in, seqnum);
}

/* Cancel transfers whose timeout passed; they complete as FP_ST_TIMED_OUT. */
static void fp_expire(fp_session_t *fs, uint64_t now)
{
    struct {
        device_t *dev;
        uint32_t ep, seqnum;
        int dir_in;
    } due[32];
    int n = 0;

    if (!fs->ndeadlines || now < fs->next_expiry_check)
        return;
    fs->next_expiry_check = now + 1000;
    EnterCriticalSection(&fs->xfer_lock);
    for (fp_xfer_t *x = fs->inflight; x && n < 32; x = x->next) {
        if (x->deadline && now >= x->deadline && !x->timed_out) {
            InterlockedExchange(&x->timed_out, 1);
            due[n].dev = x->h->dev, due[n].ep = x->urb.ep, due[n].seqnum = x->urb.seqnum, due[n].dir_in = x->urb.dir_in;
            n++;
        }
    }
    LeaveCriticalSection(&fs->xfer_lock);
    for (int i = 0; i < n; i++)
        due[i].dev->ops->cancel(due[i].dev, due[i].ep, due[i].dir_in, due[i].seqnum);
}

static void fp_dispatch(fp_session_t *fs, const fp_req_t *r)
{
    fp_handle_t *h;
    uint64_t value = 0;
    int32_t st;

    switch (r->op) {
    case FP_OP_SUBMIT:
        fp_submit(fs, r);
        return;
    case FP_OP_CANCEL:
        fp_cancel(fs, r->tag);
        return;
    case FP_OP_LIST:
        st = fp_list(fs, &value);
        break;
    case FP_OP_OPEN:
        st = fp_open(fs, r->busid, &value);
        break;
    case FP_OP_CLOSE:
        h = fp_handle(fs, r->handle);
        st = !h ? FP_ERR_NO_DEVICE : fp_release(h) ? 0 : FP_ERR_IO;
        break;
    case FP_OP_CLAIM: /* WinUSB and the emulated device give access to every interface */
    case FP_OP_RELEASE:
        h = fp_handle(fs, r->handle);
        st = !h || h->gone ? FP_ERR_NO_DEVICE : 0;
        break;
    case FP_OP_RESET: /* no bus reset: outstanding transfers are aborted */
        h = fp_handle(fs, r->handle);
        st = !h ? FP_ERR_NO_DEVICE : fp_drain(h) ? 0 : FP_ERR_IO;
        break;
    default:
        st = FP_ERR_NOT_SUPPORTED;
        break;
    }
    fp_complete(fs, r->tag, st, 0, value);
}

static int fp_take_requests(fp_session_t *fs)
{
    uint64_t head = fp_load(&fs->ctl->req_head.v);
    int n = 0;

    if (head - fs->req_tail > FP_REQS) {
        fp_break(fs, "request ring index out of range");
        return 0;
    }
    while (fs->req_tail != head && !fs->broken) {
        fp_req_t r;
        memcpy(&r, &fs->reqs[fs->req_tail % FP_REQS], sizeof r); /* copy first: the client may still write */
        fp_store(&fs->ctl->req_tail.v, ++fs->req_tail);
        fp_dispatch(fs, &r);
        n++;
    }
    return n;
}

/* ---- session ----------------------------------------------------------------------- */

/* Wait up to ms for a wake-up byte; the connection closing ends the session. */
static void fp_wait_conn(fp_session_t *fs, int ms)
{
    struct timeval tv = {ms / 1000, ms % 1000 * 1000};
    fd_set r;
    char buf[64];
    int k;

    if (ms) {
        FD_ZERO(&r);
        FD_SET(fs->conn, &r);
        if (select(0, &r, NULL, NULL, &tv) == SOCKET_ERROR) {
            fp_break(fs, NULL);
            return;
        }
    }
    /* Always try a (non-blocking) read: select() does not report this side's own
     * shutdown(), which is how agent_set_allowlist() ends a session. */
    if ((k = recv(fs->conn, buf, sizeof buf, 0)) == 0 || (k < 0 && WSAGetLastError() != WSAEWOULDBLOCK))
        fp_break(fs, NULL); /* the client closed, or the allowlist ended the session */
}

/* How long the session may sleep: until the next timeout, at most FP_IDLE_MS. */
static int fp_sleep_ms(fp_session_t *fs, uint64_t now)
{
    uint64_t first = UINT64_MAX;

    if (!fs->ndeadlines)
        return FP_IDLE_MS;
    EnterCriticalSection(&fs->xfer_lock);
    for (fp_xfer_t *x = fs->inflight; x; x = x->next)
        if (x->deadline && !x->timed_out && x->deadline < first)
            first = x->deadline;
    LeaveCriticalSection(&fs->xfer_lock);
    if (first == UINT64_MAX)
        return FP_IDLE_MS;
    return first <= now ? 0 : first - now >= FP_IDLE_MS * 1000ull ? FP_IDLE_MS : (int)((first - now) / 1000) + 1;
}

fp_session_t *fastpath_open(SOCKET conn, const fp_hello_t *hello)
{
    char name[64], vmid[40], path[160];
    WCHAR wpath[160];
    MEMORY_BASIC_INFORMATION mbi;
    fp_session_t *fs;
    HANDLE section;
    uint8_t *base = NULL;

    memcpy(name, hello->name, sizeof name);
    name[sizeof name - 1] = 0;
    if (!name[0] || name[strspn(name, FP_NAME_CHARS)] || hello->size < FP_SECTION_SIZE) {
        LOG("fast path: refused a malformed hello");
        return NULL;
    }
    agent_vm_id(vmid);
    snprintf(path, sizeof path, "Local\\WSL\\%s\\wslg\\%s", vmid, name);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 160);
    section = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, wpath);
    if (section)
        base = MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
    if (!base || !VirtualQuery(base, &mbi, sizeof mbi) || mbi.RegionSize < FP_SECTION_SIZE ||
        fp_load(&((fp_ctl_t *)base)->magic.v) != FP_MAGIC || fp_load(&((fp_ctl_t *)base)->version.v) != FP_VERSION ||
        !(fs = calloc(1, sizeof *fs))) {
        LOG("fast path: cannot use section %s (error %lu)", path, GetLastError());
        if (base)
            UnmapViewOfFile(base);
        if (section)
            CloseHandle(section);
        return NULL;
    }
    fs->conn = conn;
    fs->section = section;
    fs->base = base;
    fs->ctl = (fp_ctl_t *)base;
    fs->reqs = (fp_req_t *)(base + FP_REQ_OFF);
    fs->cpls = (fp_cpl_t *)(base + FP_CPL_OFF);
    fs->devs = (fp_dev_t *)(base + FP_DEV_OFF);
    fs->arena = base + FP_ARENA_OFF;
    InitializeCriticalSection(&fs->xfer_lock);
    InitializeCriticalSection(&fs->cpl_lock);
    fp_store(&fs->ctl->req_tail.v, 0);
    fp_store(&fs->ctl->cpl_head.v, 0);
    fp_store(&fs->ctl->srv_sleeping.v, 0);
    LOG("fast path: serving %s", name);
    return fs;
}

void fastpath_serve(fp_session_t *fs)
{
    u_long nonblocking = 1;
    uint64_t active = now_us(), checked = active;
    int leaked = 0;

    ioctlsocket(fs->conn, FIONBIO, &nonblocking); /* wake-up sends must never block a completion */
    while (!fs->broken) {
        uint64_t t;
        if (fp_take_requests(fs))
            active = now_us();
        t = now_us();
        fp_expire(fs, t);
        if (t - checked >= FP_CONN_CHECK_US) { /* notice a closed connection while busy */
            checked = t;
            fp_wait_conn(fs, 0);
        }
        if (t - active < FP_SPIN_NS / 1000) {
            fp_relax();
            continue;
        }
        fp_store(&fs->ctl->srv_sleeping.v, 1);
        fp_fence();
        if (fp_load(&fs->ctl->req_head.v) == fs->req_tail)
            fp_wait_conn(fs, fp_sleep_ms(fs, t));
        fp_store(&fs->ctl->srv_sleeping.v, 0);
        active = checked = now_us();
    }
    for (int i = 0; i < FP_MAX_OPEN; i++)
        if (fs->handles[i].dev && !fp_release(&fs->handles[i]))
            leaked = 1;
    if (leaked) { /* a late completion would still write into fs and the section */
        LOG("fast path: abandoning session state");
        return;
    }
    LOG("fast path: client disconnected");
    UnmapViewOfFile(fs->base);
    CloseHandle(fs->section);
    DeleteCriticalSection(&fs->xfer_lock);
    DeleteCriticalSection(&fs->cpl_lock);
    free(fs);
}
