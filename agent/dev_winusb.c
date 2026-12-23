/*
 * WinUSB backend: drives a device that Windows already runs on its WinUSB
 * driver (for example a USRP B210 on Ettus's driver package) without capturing
 * it: no driver swap, no port cycle, no administrator rights. The fast path
 * (fastpath.c) uses it. Transfers are overlapped WinUsb_* calls completed on an
 * I/O completion port; cancelling one transfer is CancelIoEx on its OVERLAPPED.
 * Bulk IN pipes run with WinUSB's RAW_IO policy: without it WinUSB sends a
 * pipe's reads to the host controller one at a time, which held a B210 to
 * 59 MB/s with 7680-byte reads. RAW_IO reads must be whole packets, so a read
 * of another length goes through a bounce buffer rounded up to the next packet.
 */
#include "device.h"

#include <cfgmgr32.h>
#include <winusb.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define QUIT_KEY ((ULONG_PTR)1)
#define MAX_IFS 32

typedef struct wreq wreq_t;

struct wreq {
    OVERLAPPED ov;
    urb_t *urb;
    volatile LONG refs; /* the submitting thread and the completion */
    int issued;         /* the WinUsb_* call returned; CancelIoEx can find it */
    int cancel;         /* cancel as soon as it is issued */
    uint8_t *bounce;    /* RAW_IO read of a length that is not whole packets: read here (after the wreq), then copy */
    wreq_t *prev, *next; /* in flight */
};

typedef struct {
    WCHAR path[512];                     /* WinUSB device interface */
    HANDLE file;
    WINUSB_INTERFACE_HANDLE ifh[MAX_IFS]; /* [0] from WinUsb_Initialize, then the associated interfaces */
    int nifs;
    WINUSB_INTERFACE_HANDLE pipe_if[32];  /* owner of pipe (ep & 0xF) | (IN ? 16 : 0) */
    uint8_t zlp[16];                      /* SHORT_PACKET_TERMINATE currently set on OUT pipe ep */
    USHORT raw_mps[16];                   /* IN pipe ep runs RAW_IO with packets this long; 0 = no RAW_IO */
    HANDLE iocp, thread;
    int skip;                            /* immediate completions post no packet (FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) */
    CRITICAL_SECTION lock;               /* inflight, issued, cancel */
    wreq_t *inflight;
} wusb_t;

/* ---- finding the WinUSB interface --------------------------------------------------- */

static int parse_wguid(const WCHAR *s, GUID *g)
{
    unsigned d1, d2, d3, b[8];

    if (*s == L'{')
        s++;
    if (swscanf(s, L"%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5],
                &b[6], &b[7]) != 11)
        return -1;
    g->Data1 = d1;
    g->Data2 = (USHORT)d2;
    g->Data3 = (USHORT)d3;
    for (int i = 0; i < 8; i++)
        g->Data4[i] = (UCHAR)b[i];
    return 0;
}

/* The device's WinUSB interface path, through the GUIDs its driver package
 * registers (DeviceInterfaceGUIDs or DeviceInterfaceGUID), as libusb does. */
static int winusb_path(DEVINST dn, const WCHAR *id, WCHAR *out, ULONG cch)
{
    WCHAR guids[1024];
    DWORD size = sizeof guids - 2 * sizeof(WCHAR); /* room for the double NUL */
    HKEY key;
    LONG rc;

    memset(guids, 0, sizeof guids);
    if (CM_Open_DevNode_Key(dn, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting, &key, CM_REGISTRY_HARDWARE) !=
        CR_SUCCESS)
        return -1;
    rc = RegQueryValueExW(key, L"DeviceInterfaceGUIDs", NULL, NULL, (BYTE *)guids, &size);
    if (rc != ERROR_SUCCESS) {
        size = sizeof guids - 2 * sizeof(WCHAR);
        rc = RegQueryValueExW(key, L"DeviceInterfaceGUID", NULL, NULL, (BYTE *)guids, &size);
    }
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS)
        return -1;
    for (const WCHAR *g = guids; *g; g += wcslen(g) + 1) {
        GUID guid;
        ULONG len = 0;
        if (!parse_wguid(g, &guid) &&
            CM_Get_Device_Interface_List_SizeW(&len, &guid, (DEVINSTID_W)id, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) ==
                CR_SUCCESS &&
            len > 1 && len <= cch &&
            CM_Get_Device_Interface_ListW(&guid, (DEVINSTID_W)id, out, len, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) ==
                CR_SUCCESS)
            return 0;
    }
    return -1;
}

/* ---- transfers ------------------------------------------------------------------------ */

static int32_t wusb_errno(const device_t *dev, DWORD err)
{
    switch (err) {
    case ERROR_OPERATION_ABORTED: return -LNX_ECONNRESET;
    case ERROR_SEM_TIMEOUT: return -LNX_ETIME;
    case ERROR_GEN_FAILURE: return -LNX_EPIPE; /* how WinUSB reports a stall */
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_FILE_NOT_FOUND:
    case ERROR_BAD_COMMAND:
    case ERROR_INVALID_HANDLE: return -LNX_ENODEV;
    }
    {
        /* log the first occurrence of each other Win32 error, for diagnosis */
        static volatile LONG seen[64];
        if (err < 64 * 32 && !(InterlockedOr(&seen[err / 32], (LONG)(1u << (err % 32))) & (LONG)(1u << (err % 32))))
            LOG("%s: WinUSB transfer failed with Win32 error %lu", dev->info.busid, err);
    }
    return -LNX_EPROTO;
}

static void wreq_put(wreq_t *r)
{
    if (InterlockedDecrement(&r->refs) == 0)
        free(r);
}

/* A WinUsb_* call finished (err = Win32 error, 0 on success). */
static void wusb_finish(device_t *dev, wreq_t *r, DWORD err, DWORD n)
{
    wusb_t *w = dev->priv;
    urb_t *u = r->urb;

    EnterCriticalSection(&w->lock);
    if (r->prev)
        r->prev->next = r->next;
    else
        w->inflight = r->next;
    if (r->next)
        r->next->prev = r->prev;
    LeaveCriticalSection(&w->lock);
    u->actual_length = n < u->length ? n : u->length;
    u->status = err ? wusb_errno(dev, err) : 0;
    if (r->bounce && u->actual_length)
        memcpy(u->buf, r->bounce, u->actual_length);
    if (!err && n > u->length) /* the device sent more than asked for, into the bounce buffer's tail */
        u->status = -LNX_EOVERFLOW;
    if (!err && u->dir_in && (u->flags & URB_SHORT_NOT_OK) && u->actual_length < u->length)
        u->status = -LNX_EREMOTEIO;
    wreq_put(r);
    session_complete(u);
}

static DWORD WINAPI wusb_completions(LPVOID p)
{
    device_t *dev = p;
    wusb_t *w = dev->priv;

    for (;;) {
        DWORD n;
        ULONG_PTR key;
        OVERLAPPED *ov = NULL;
        BOOL ok = GetQueuedCompletionStatus(w->iocp, &n, &key, &ov, INFINITE);
        if (!ov) {
            if (key == QUIT_KEY)
                return 0;
            continue;
        }
        wusb_finish(dev, CONTAINING_RECORD(ov, wreq_t, ov), ok ? 0 : GetLastError(), n);
    }
}

static void wusb_submit(device_t *dev, urb_t *u)
{
    wusb_t *w = dev->priv;
    ULONG mps = u->ep && u->dir_in ? w->raw_mps[u->ep] : 0;
    ULONG len = !mps ? u->length : u->length ? (u->length + mps - 1) / mps * mps : mps; /* RAW_IO: whole packets */
    wreq_t *r = calloc(1, sizeof *r + (len != u->length ? len : 0));
    BOOL ok;

    if (!r) {
        u->status = -LNX_ENOMEM;
        session_complete(u);
        return;
    }
    if (len != u->length)
        r->bounce = (uint8_t *)(r + 1);
    r->urb = u;
    r->refs = 2;
    EnterCriticalSection(&w->lock);
    r->next = w->inflight;
    if (w->inflight)
        w->inflight->prev = r;
    w->inflight = r;
    LeaveCriticalSection(&w->lock);

    if (u->ep == 0) {
        WINUSB_SETUP_PACKET sp;
        sp.RequestType = u->setup[0];
        sp.Request = u->setup[1];
        sp.Value = (USHORT)(u->setup[2] | u->setup[3] << 8);
        sp.Index = (USHORT)(u->setup[4] | u->setup[5] << 8);
        sp.Length = (USHORT)(u->setup[6] | u->setup[7] << 8);
        if (sp.RequestType == 0x02 && sp.Request == 0x01 && sp.Value == 0) {
            /* CLEAR_FEATURE(ENDPOINT_HALT): WinUSB wants WinUsb_ResetPipe, which also resets the toggle */
            UCHAR pipe = (UCHAR)sp.Index;
            WINUSB_INTERFACE_HANDLE h = w->pipe_if[(pipe & 0xF) | (pipe & 0x80 ? 16 : 0)];
            ok = h && WinUsb_ResetPipe(h, pipe);
            wusb_finish(dev, r, ok ? 0 : h ? GetLastError() : ERROR_INVALID_PARAMETER, 0);
            wreq_put(r);
            return;
        }
        ok = WinUsb_ControlTransfer(w->ifh[0], sp, u->buf, u->length, NULL, &r->ov);
    } else {
        UCHAR pipe = (UCHAR)(u->ep | (u->dir_in ? 0x80 : 0));
        WINUSB_INTERFACE_HANDLE h = w->pipe_if[u->ep | (u->dir_in ? 16 : 0)];
        if (!h) {
            wusb_finish(dev, r, ERROR_INVALID_PARAMETER, 0);
            wreq_put(r);
            return;
        }
        if (!u->dir_in && !!(u->flags & URB_ZERO_PACKET) != w->zlp[u->ep]) {
            UCHAR on = !!(u->flags & URB_ZERO_PACKET); /* WinUSB only offers this per pipe */
            if (WinUsb_SetPipePolicy(h, pipe, SHORT_PACKET_TERMINATE, sizeof on, &on))
                w->zlp[u->ep] = on;
        }
        ok = u->dir_in ? WinUsb_ReadPipe(h, pipe, r->bounce ? r->bounce : u->buf, len, NULL, &r->ov)
                       : WinUsb_WritePipe(h, pipe, u->buf, u->length, NULL, &r->ov);
    }
    if (ok && w->skip) { /* done already, and no completion packet will follow */
        DWORD n = 0;
        GetOverlappedResult(w->file, &r->ov, &n, FALSE);
        wusb_finish(dev, r, 0, n);
    } else if (!ok && GetLastError() != ERROR_IO_PENDING) {
        wusb_finish(dev, r, GetLastError(), 0);
    } else { /* the completion port finishes it */
        EnterCriticalSection(&w->lock);
        r->issued = 1;
        if (r->cancel)
            CancelIoEx(w->file, &r->ov);
        LeaveCriticalSection(&w->lock);
    }
    wreq_put(r);
}

static void wusb_cancel(device_t *dev, uint32_t ep, int dir_in, uint32_t seqnum)
{
    wusb_t *w = dev->priv;

    (void)ep, (void)dir_in;
    EnterCriticalSection(&w->lock);
    for (wreq_t *r = w->inflight; r; r = r->next) {
        if (r->urb->seqnum == seqnum) {
            r->cancel = 1;
            if (r->issued)
                CancelIoEx(w->file, &r->ov);
            break;
        }
    }
    LeaveCriticalSection(&w->lock);
}

static void wusb_detach(device_t *dev)
{
    wusb_t *w = dev->priv;
    CancelIoEx(w->file, NULL); /* every request issued on the handle */
}

/* ---- open / close --------------------------------------------------------------------- */

/* Put a bulk IN pipe on RAW_IO (see the top of the file). A read longer than
 * the pipe's MAXIMUM_TRANSFER_SIZE then fails, so the limit is logged (0 if
 * WinUSB does not tell). */
static void raw_io_on(device_t *dev, WINUSB_INTERFACE_HANDLE h, const WINUSB_PIPE_INFORMATION *p)
{
    wusb_t *w = dev->priv;
    UCHAR on = TRUE;
    ULONG max = 0, size = sizeof max;

    if (!WinUsb_SetPipePolicy(h, p->PipeId, RAW_IO, sizeof on, &on)) {
        LOG("%s: RAW_IO refused on pipe 0x%02x (error %lu)", dev->info.busid, p->PipeId, GetLastError());
        return;
    }
    WinUsb_GetPipePolicy(h, p->PipeId, MAXIMUM_TRANSFER_SIZE, &size, &max);
    w->raw_mps[p->PipeId & 0xF] = p->MaximumPacketSize;
    LOG("%s: pipe 0x%02x on RAW_IO, %u-byte packets, reads up to %lu bytes", dev->info.busid, p->PipeId,
        p->MaximumPacketSize, max);
}

static int wusb_open(device_t *dev)
{
    wusb_t *w = dev->priv;
    DWORD err;

    w->file = CreateFileW(w->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    if (w->file == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        LOG("%s: cannot open its WinUSB interface (error %lu)%s", dev->info.busid, err,
            err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION ? ": another program has it open" : "");
        return err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION ? ST_DEV_BUSY : ST_DEV_ERR;
    }
    if (!WinUsb_Initialize(w->file, &w->ifh[0])) {
        LOG("%s: WinUsb_Initialize failed (error %lu)", dev->info.busid, GetLastError());
        return ST_DEV_ERR;
    }
    w->nifs = 1;
    while (w->nifs < MAX_IFS && WinUsb_GetAssociatedInterface(w->ifh[0], (UCHAR)(w->nifs - 1), &w->ifh[w->nifs]))
        w->nifs++;
    for (int i = 0; i < w->nifs; i++) {
        USB_INTERFACE_DESCRIPTOR id;
        if (!WinUsb_QueryInterfaceSettings(w->ifh[i], 0, &id))
            continue;
        for (UCHAR k = 0; k < id.bNumEndpoints; k++) {
            WINUSB_PIPE_INFORMATION p;
            if (!WinUsb_QueryPipe(w->ifh[i], 0, k, &p))
                continue;
            w->pipe_if[(p.PipeId & 0xF) | (p.PipeId & 0x80 ? 16 : 0)] = w->ifh[i];
            if (p.PipeType == UsbdPipeTypeBulk && (p.PipeId & 0x80))
                raw_io_on(dev, w->ifh[i], &p);
        }
    }
    w->skip = SetFileCompletionNotificationModes(w->file, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
    if (!(w->iocp = CreateIoCompletionPort(w->file, NULL, 0, 1)) ||
        !(w->thread = CreateThread(NULL, 0, wusb_completions, dev, 0, NULL))) {
        LOG("%s: cannot start WinUSB completions (error %lu)", dev->info.busid, GetLastError());
        return ST_DEV_ERR;
    }
    SetThreadPriority(w->thread, THREAD_PRIORITY_TIME_CRITICAL);
    LOG("%s: opened on WinUSB, %d interface(s)", dev->info.busid, w->nifs);
    return ST_OK;
}

/* All URBs have completed (or none was ever submitted): free everything. */
static void wusb_close(device_t *dev)
{
    wusb_t *w = dev->priv;

    if (w->thread) {
        PostQueuedCompletionStatus(w->iocp, 0, QUIT_KEY, NULL);
        WaitForSingleObject(w->thread, INFINITE);
        CloseHandle(w->thread);
    }
    if (w->iocp)
        CloseHandle(w->iocp);
    for (int i = w->nifs - 1; i >= 0; i--)
        WinUsb_Free(w->ifh[i]);
    if (w->file != INVALID_HANDLE_VALUE)
        CloseHandle(w->file);
    DeleteCriticalSection(&w->lock);
    free(w);
    free(dev);
}

static const struct device_ops winusb_ops = {wusb_open, wusb_submit, wusb_cancel, wusb_detach, wusb_close};

device_t *winusb_device_create(const device_t *listed)
{
    WCHAR id[MAX_DEVICE_ID_LEN], service[64], path[512];
    ULONG size = sizeof service;
    DEVINST dn;
    device_t *d;
    wusb_t *w;

    if (!MultiByteToWideChar(CP_UTF8, 0, listed->info.path, -1, id, MAX_DEVICE_ID_LEN) ||
        CM_Locate_DevNodeW(&dn, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
        CM_Get_DevNode_Registry_PropertyW(dn, CM_DRP_SERVICE, NULL, service, &size, 0) != CR_SUCCESS ||
        _wcsicmp(service, L"WinUSB") || winusb_path(dn, id, path, 512))
        return NULL;
    d = calloc(1, sizeof *d);
    w = calloc(1, sizeof *w);
    if (!d || !w) {
        free(d);
        free(w);
        return NULL;
    }
    d->info = listed->info;
    memcpy(d->ifs, listed->ifs, sizeof d->ifs);
    memcpy(d->desc, listed->desc, sizeof d->desc);
    memcpy(d->dev_desc, listed->dev_desc, sizeof d->dev_desc);
    d->conn = INVALID_SOCKET;
    d->ops = &winusb_ops;
    d->priv = w;
    wcscpy(w->path, path);
    w->file = INVALID_HANDLE_VALUE;
    InitializeCriticalSection(&w->lock);
    return d;
}
