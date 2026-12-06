/*
 * USB/IP URB phase for one attached device: read CMD_SUBMIT / CMD_UNLINK from
 * the client, hand URBs to the device backend, send RET_SUBMIT / RET_UNLINK.
 *
 * Rules (from Linux vhci_hcd and usbipd-win's experience):
 *  - Replies go out in submission order per endpoint, whatever order the
 *    backend completes in; otherwise streamed data (e.g. SDR samples) reorders.
 *  - Each URB gets exactly one of RET_SUBMIT or RET_UNLINK(-ECONNRESET). A
 *    RET_SUBMIT for a URB the client already gave back is a fatal protocol
 *    error that drops the device, and RET_UNLINK(0) must never overtake its
 *    URB's RET_SUBMIT. Queueing, table removal and sending share one lock.
 */
#include "device.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RX_BUF_SIZE (512 * 1024)
#define HASH_SIZE 1024
#define NUM_EP_QUEUES 32 /* ep 0 shares one queue; ep 1..15 x {OUT, IN} */
#define MAX_TRANSFER (64u << 20)
#define MAX_ISO_PACKETS 1024

struct session {
    SOCKET s;
    device_t *dev;
    CRITICAL_SECTION lock; /* table, queues, socket writes */
    urb_t *table[HASH_SIZE];
    urb_t *qhead[NUM_EP_QUEUES], *qtail[NUM_EP_QUEUES];
    volatile LONG inflight; /* URBs not yet replied, +1 held by the session itself */
    HANDLE drained;         /* signalled when inflight drops to 0 */
    int tx_dead;
    uint8_t *rx;
    size_t rx_pos, rx_len;
    uint64_t n_submit, n_unlink, bytes_in, bytes_out;
};

/* ---- socket helpers ---------------------------------------------------------- */

static int rx_exact(session_t *s, void *dst, size_t n)
{
    uint8_t *d = dst;

    while (n) {
        if (s->rx_pos == s->rx_len) {
            int k;
            if (n >= RX_BUF_SIZE) { /* large payload: receive straight into place */
                k = recv(s->s, (char *)d, n > INT_MAX ? INT_MAX : (int)n, 0);
                if (k <= 0)
                    return -1;
                d += k;
                n -= (size_t)k;
                continue;
            }
            k = recv(s->s, (char *)s->rx, RX_BUF_SIZE, 0);
            if (k <= 0)
                return -1;
            s->rx_pos = 0;
            s->rx_len = (size_t)k;
        }
        size_t c = s->rx_len - s->rx_pos;
        if (c > n)
            c = n;
        memcpy(d, s->rx + s->rx_pos, c);
        s->rx_pos += c;
        d += c;
        n -= c;
    }
    return 0;
}

/* Send every buffer completely. Caller holds s->lock. */
static int tx_all(session_t *s, WSABUF *b, DWORD nb)
{
    while (nb) {
        DWORD sent = 0;
        if (WSASend(s->s, b, nb, &sent, 0, NULL, NULL) == SOCKET_ERROR || sent == 0)
            return -1;
        while (nb && sent >= b->len) {
            sent -= b->len;
            b++;
            nb--;
        }
        if (nb && sent) {
            b->buf += sent;
            b->len -= sent;
        }
    }
    return 0;
}

/* ---- in-flight table and per-endpoint queues ------------------------------------- */

static int ep_index(const urb_t *u)
{
    return u->ep == 0 ? 0 : (int)(u->ep & 0xF) | (u->dir_in ? 16 : 0);
}

static void table_insert(session_t *s, urb_t *u)
{
    urb_t **head = &s->table[u->seqnum & (HASH_SIZE - 1)];
    u->hnext = *head;
    *head = u;
}

static urb_t *table_find(session_t *s, uint32_t seqnum)
{
    for (urb_t *u = s->table[seqnum & (HASH_SIZE - 1)]; u; u = u->hnext)
        if (u->seqnum == seqnum)
            return u;
    return NULL;
}

static void table_remove(session_t *s, urb_t *u)
{
    urb_t **pp = &s->table[u->seqnum & (HASH_SIZE - 1)];
    while (*pp && *pp != u)
        pp = &(*pp)->hnext;
    if (*pp)
        *pp = u->hnext;
}

/* ---- URBs -------------------------------------------------------------------------- */

static void urb_free(urb_t *u)
{
    if (u->buf_alloc)
        free(u->buf_alloc);
    else if (u->buf_owned)
        free(u->buf);
    free(u->iso);
    free(u);
}

uint8_t *urb_in_buffer(urb_t *u)
{
    if (!u->buf && u->length) {
        u->buf = malloc(u->length);
        u->buf_owned = u->buf != NULL;
    }
    return u->buf;
}

/* Send the reply for one URB. Caller holds s->lock. */
static void send_reply(session_t *s, urb_t *u)
{
    struct usbip_header h;
    struct usbip_iso_packet_descriptor *iso_be = NULL;
    WSABUF b[3];
    DWORD nb = 0;

    memset(&h, 0, sizeof h);
    if (u->unlink_seqnum) {
        /* the client cancelled it: answer the unlink, never the submit */
        h.base.command = htonl(USBIP_RET_UNLINK);
        h.base.seqnum = htonl(u->unlink_seqnum);
        h.u.ret_unlink.status = (int32_t)htonl((uint32_t)-LNX_ECONNRESET);
        b[nb].len = sizeof h;
        b[nb++].buf = (char *)&h;
    } else {
        uint32_t data = u->dir_in ? u->actual_length : 0;
        h.base.command = htonl(USBIP_RET_SUBMIT);
        h.base.seqnum = htonl(u->seqnum);
        h.u.ret_submit.status = (int32_t)htonl((uint32_t)u->status);
        h.u.ret_submit.actual_length = (int32_t)htonl(u->actual_length);
        h.u.ret_submit.start_frame = (int32_t)htonl((uint32_t)u->start_frame);
        h.u.ret_submit.number_of_packets = (int32_t)htonl((uint32_t)u->number_of_packets);
        h.u.ret_submit.error_count = (int32_t)htonl((uint32_t)u->error_count);
        b[nb].len = sizeof h;
        b[nb++].buf = (char *)&h;
        if (data && u->buf) { /* iso IN data is packed by the backend */
            b[nb].len = data;
            b[nb++].buf = (char *)u->buf;
            s->bytes_in += data;
        }
        if (u->number_of_packets > 0 && u->iso &&
            (iso_be = malloc((size_t)u->number_of_packets * sizeof *iso_be))) {
            for (int i = 0; i < u->number_of_packets; i++) {
                iso_be[i].offset = htonl(u->iso[i].offset);
                iso_be[i].length = htonl(u->iso[i].length);
                iso_be[i].actual_length = htonl(u->iso[i].actual_length);
                iso_be[i].status = htonl(u->iso[i].status);
            }
            b[nb].len = (ULONG)u->number_of_packets * sizeof *iso_be;
            b[nb++].buf = (char *)iso_be;
        }
    }
    if (!s->tx_dead && tx_all(s, b, nb))
        s->tx_dead = 1;
    free(iso_be);
}

void session_complete(urb_t *u)
{
    session_t *s = u->sess;
    int i = ep_index(u);
    LONG freed = 0;

    if (u->owner_complete) { /* a fast path URB */
        u->owner_complete(u);
        return;
    }

    EnterCriticalSection(&s->lock);
    u->done = 1;
    /* flush every completed URB at the head of this endpoint's queue, in order */
    while (s->qhead[i] && s->qhead[i]->done) {
        urb_t *h = s->qhead[i];
        s->qhead[i] = h->qnext;
        if (!s->qhead[i])
            s->qtail[i] = NULL;
        table_remove(s, h);
        send_reply(s, h);
        urb_free(h);
        freed++;
    }
    LeaveCriticalSection(&s->lock);
    if (freed && InterlockedAdd(&s->inflight, -freed) == 0)
        SetEvent(s->drained); /* last touch of s: the session may be freed after this */
}

/* ---- requests ------------------------------------------------------------------------ */

static int handle_submit(session_t *s, const struct usbip_header *h)
{
    const struct usbip_header_cmd_submit *c = &h->u.cmd_submit;
    int32_t len = (int32_t)ntohl((uint32_t)c->transfer_buffer_length);
    urb_t *u = calloc(1, sizeof *u);
    int i;

    if (!u)
        return -1;
    u->sess = s;
    u->seqnum = ntohl(h->base.seqnum);
    u->ep = ntohl(h->base.ep);
    u->dir_in = ntohl(h->base.direction) == USBIP_DIR_IN;
    u->flags = ntohl(c->transfer_flags);
    u->start_frame = (int32_t)ntohl((uint32_t)c->start_frame);
    u->number_of_packets = (int32_t)ntohl((uint32_t)c->number_of_packets);
    u->interval = (int32_t)ntohl((uint32_t)c->interval);
    memcpy(u->setup, c->setup, sizeof u->setup);
    if (len < 0 || (uint32_t)len > MAX_TRANSFER || u->ep > 15 ||
        u->number_of_packets > MAX_ISO_PACKETS) {
        LOG("bad CMD_SUBMIT seq %u (len %d, ep %u, packets %d)", u->seqnum, len, u->ep,
            u->number_of_packets);
        urb_free(u);
        return -1;
    }
    u->length = (uint32_t)len;

    if (!u->dir_in && len) {
        u->buf = malloc((size_t)len);
        u->buf_owned = 1;
        if (!u->buf || rx_exact(s, u->buf, (size_t)len)) {
            urb_free(u);
            return -1;
        }
        s->bytes_out += (uint64_t)len;
    }
    if (u->number_of_packets > 0) {
        size_t n = (size_t)u->number_of_packets * sizeof *u->iso;
        u->iso = malloc(n);
        if (!u->iso || rx_exact(s, u->iso, n)) {
            urb_free(u);
            return -1;
        }
        for (int k = 0; k < u->number_of_packets; k++) {
            u->iso[k].offset = ntohl(u->iso[k].offset);
            u->iso[k].length = ntohl(u->iso[k].length);
            u->iso[k].actual_length = ntohl(u->iso[k].actual_length);
            u->iso[k].status = ntohl(u->iso[k].status);
        }
    }

    s->n_submit++;
    i = ep_index(u);
    InterlockedIncrement(&s->inflight);
    EnterCriticalSection(&s->lock);
    table_insert(s, u);
    if (s->qtail[i])
        s->qtail[i]->qnext = u;
    else
        s->qhead[i] = u;
    s->qtail[i] = u;
    LeaveCriticalSection(&s->lock);
    s->dev->ops->submit(s->dev, u);
    return 0;
}

static int handle_unlink(session_t *s, const struct usbip_header *h)
{
    uint32_t useq = ntohl(h->base.seqnum);
    uint32_t target = ntohl(h->u.cmd_unlink.seqnum);
    uint32_t ep = 0;
    int dir_in = 0, cancel = 0;
    urb_t *u;

    s->n_unlink++;
    EnterCriticalSection(&s->lock);
    u = table_find(s, target);
    if (u) {
        if (!u->unlink_seqnum) {
            u->unlink_seqnum = useq; /* its reply becomes RET_UNLINK(-ECONNRESET) */
            if (!u->done) {
                cancel = 1;
                ep = u->ep;
                dir_in = u->dir_in;
            }
        }
    } else {
        /* already replied: its RET_SUBMIT went out before this point */
        struct usbip_header r;
        WSABUF b;
        memset(&r, 0, sizeof r);
        r.base.command = htonl(USBIP_RET_UNLINK);
        r.base.seqnum = htonl(useq);
        b.len = sizeof r;
        b.buf = (char *)&r;
        if (!s->tx_dead && tx_all(s, &b, 1))
            s->tx_dead = 1;
    }
    LeaveCriticalSection(&s->lock);
    if (cancel)
        s->dev->ops->cancel(s->dev, ep, dir_in, target);
    return 0;
}

void session_abort(session_t *s)
{
    shutdown(s->s, SD_BOTH); /* the reader's recv fails and teardown starts */
}

int session_run(SOCKET sock, device_t *dev)
{
    session_t *s = calloc(1, sizeof *s);
    struct usbip_header h;
    int bufsz = 8 << 20;

    if (!s || !(s->rx = malloc(RX_BUF_SIZE))) {
        free(s);
        return 0;
    }
    s->s = sock;
    s->dev = dev;
    s->inflight = 1; /* the session's own reference, dropped at teardown */
    InitializeCriticalSectionAndSpinCount(&s->lock, 4000);
    s->drained = CreateEventW(NULL, TRUE, FALSE, NULL);
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (char *)&bufsz, sizeof bufsz);
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (char *)&bufsz, sizeof bufsz);

    for (;;) {
        uint32_t cmd;
        if (rx_exact(s, &h, sizeof h))
            break;
        cmd = ntohl(h.base.command);
        if (cmd == USBIP_CMD_SUBMIT) {
            if (handle_submit(s, &h))
                break;
        } else if (cmd == USBIP_CMD_UNLINK) {
            if (handle_unlink(s, &h))
                break;
        } else {
            LOG("unexpected USB/IP command %u, closing session", cmd);
            break;
        }
    }

    /* No more requests: fail further sends fast, abort in-flight work, drain. */
    shutdown(sock, SD_BOTH);
    dev->ops->detach(dev);
    if (InterlockedDecrement(&s->inflight) == 0)
        SetEvent(s->drained);
    if (WaitForSingleObject(s->drained, 15000) != WAIT_OBJECT_0) {
        /* A transfer never completed. Leak the session rather than free memory a
         * late completion would still touch. */
        LOG("session %s: %ld URBs did not complete; abandoning session state", dev->info.busid,
            s->inflight);
        return -1;
    }
    LOG("session %s: %llu URBs (%llu unlinked), %.1f MB in, %.1f MB out", dev->info.busid,
        (unsigned long long)s->n_submit, (unsigned long long)s->n_unlink, s->bytes_in / 1e6,
        s->bytes_out / 1e6);
    DeleteCriticalSection(&s->lock);
    CloseHandle(s->drained);
    free(s->rx);
    free(s);
    return 0;
}
