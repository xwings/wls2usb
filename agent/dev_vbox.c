/*
 * VBoxUSB backend: capture a real USB device with the VBoxUSB / VBoxUSBMon
 * drivers that usbipd-win installs (signed, HVCI-compatible) and forward URBs
 * to it with overlapped I/O on an I/O completion port.
 *
 * The capture/release sequence and the VBoxUSB IOCTL interface follow
 * usbipd-win (https://github.com/dorssel/usbipd-win, GPL-3.0-only):
 * ConnectedClient.cs, RestartingDevice.cs, AttachedEndpoint.cs, Interop/VBoxUsb*.cs.
 *
 * Capturing needs administrator rights: it unloads the device's Windows driver.
 */
#include "device.h"

#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>
#include <usbiodef.h>
#include <usbioctl.h>
#include <winioctl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---- VBoxUSB / VBoxUSBMon interface (VirtualBox usblib-win.h, usbfilter.h) ---- */

DEFINE_GUID(GUID_CLASS_VBOXUSB, 0x00873fdf, 0xcafe, 0x80ee, 0xaa, 0x5e, 0x00, 0xc0, 0x4f, 0xb1, 0x72, 0x0b);

#define VBOX_CTL(f) CTL_CODE(FILE_DEVICE_UNKNOWN, (f), METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define SUPUSB_IOCTL_GET_DEVICE           VBOX_CTL(0x603)
#define SUPUSB_IOCTL_SEND_URB             VBOX_CTL(0x607)
#define SUPUSB_IOCTL_USB_SELECT_INTERFACE VBOX_CTL(0x609)
#define SUPUSB_IOCTL_USB_SET_CONFIG       VBOX_CTL(0x60a)
#define SUPUSB_IOCTL_USB_CLAIM_DEVICE     VBOX_CTL(0x60b)
#define SUPUSB_IOCTL_USB_CLEAR_ENDPOINT   VBOX_CTL(0x60e)
#define SUPUSB_IOCTL_GET_VERSION          VBOX_CTL(0x60f)
#define SUPUSB_IOCTL_USB_ABORT_ENDPOINT   VBOX_CTL(0x610)
#define SUPUSBFLT_IOCTL_GET_VERSION       VBOX_CTL(0x610)
#define SUPUSBFLT_IOCTL_ADD_FILTER        VBOX_CTL(0x611)
#define SUPUSBFLT_IOCTL_REMOVE_FILTER     VBOX_CTL(0x612)

#define USBDRV_MAJOR_VERSION 5
#define USBMON_MAJOR_VERSION 5
#define VBOX_STUB_ID L"USB\\VID_80EE&PID_CAFE"

enum { XFER_CTRL = 0, XFER_ISOC, XFER_BULK, XFER_INTR, XFER_MSG };
enum { DIR_SETUP = 0, DIR_IN, DIR_OUT };
enum { XERR_OK = 0, XERR_STALL, XERR_DNR, XERR_CRC, XERR_NAC, XERR_UNDERRUN, XERR_OVERRUN };
#define USBSUP_FLAG_SHORT_OK 1

#define USBFILTER_MAGIC 0x19670408u
#define USBFILTER_TYPE_CAPTURE 4
#define USBFILTER_MATCH_IGNORE 1
#define USBFILTER_MATCH_NUM_EXACT 3
enum { FLT_VENDOR, FLT_PRODUCT, FLT_REV, FLT_CLASS, FLT_SUBCLASS, FLT_PROTOCOL, FLT_BUS, FLT_PORT,
       FLT_MANUFACTURER, FLT_PRODUCT_STR, FLT_SERIAL, FLT_END };

#pragma pack(push, 4)
typedef struct { uint32_t major, minor; } usbsup_version_t;
typedef struct { uint16_t cb, off; uint32_t stat; } usbsup_isopkt_t;
typedef struct {
    uint32_t type, ep, dir, flags, error;
    uint64_t len;
    void *buf;
    uint32_t num_iso;
    usbsup_isopkt_t iso[8];
} usbsup_urb_t;
typedef struct { uint16_t match, value; } usbfilter_field_t;
typedef struct {
    uint32_t magic, type;
    usbfilter_field_t fields[FLT_END];
    uint32_t off_cur_end;
    char strtab[256];
} usbfilter_t;
typedef struct { uint64_t id; int32_t rc; } usbsup_fltaddout_t;
#pragma pack(pop)

_Static_assert(sizeof(usbsup_urb_t) == 104, "USBSUP_URB layout");
_Static_assert(sizeof(usbfilter_t) == 312, "USBFILTER layout");
_Static_assert(sizeof(usbsup_fltaddout_t) == 12, "USBSUP_FLTADDOUT layout");

/* ---- backend state --------------------------------------------------------------- */

#define QUIT_KEY ((ULONG_PTR)1)

typedef struct {
    WCHAR instance_id[MAX_DEVICE_ID_LEN]; /* original Windows device */
    WCHAR stub_id[MAX_DEVICE_ID_LEN];     /* VBoxUSB devnode while captured */
    unsigned bus, port;
    HANDLE mon;                           /* VBoxUSBMon handle; owns the capture filter */
    uint64_t filter_id;
    HANDLE h;                             /* claimed VBoxUSB device, overlapped */
    HCMNOTIFICATION notify;               /* PnP removal watch on h, live during the session */
    HANDLE iocp, thread, sync_event;
    volatile LONG pending[32];            /* URBs in flight per (ep, dir) */
    LONG holdoff[32];                     /* unlinks seen while URBs were pending */
    volatile LONG gone;                   /* device unplugged */
} vbox_t;

typedef struct {
    urb_t *urb;
    volatile LONG remaining; /* sub-requests still in flight */
} viso_t;

typedef struct {
    OVERLAPPED ov;
    usbsup_urb_t su;
    urb_t *urb;
    viso_t *iso;   /* set for isochronous sub-requests */
    int iso_first; /* index of this sub-request's first packet */
    int epi;
} vreq_t;

static int epi_of(uint32_t ep, int dir_in) { return (int)(ep & 0xF) | (dir_in ? 16 : 0); }

/* ---- CfgMgr32 helpers -------------------------------------------------------------- */

static int prop_string(DEVINST dn, const DEVPROPKEY *key, WCHAR *out, ULONG cch)
{
    DEVPROPTYPE type;
    ULONG size = cch * sizeof(WCHAR);
    if (CM_Get_DevNode_PropertyW(dn, key, &type, (PBYTE)out, &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING)
        return -1;
    return 0;
}

/* Bus ID from "Port_#0003.Hub_#0002" -> bus 2, port 3 (same scheme as usbipd-win). */
static int devnode_busid(DEVINST dn, unsigned *bus, unsigned *port)
{
    WCHAR loc[128];
    if (prop_string(dn, &DEVPKEY_Device_LocationInfo, loc, 128) ||
        swscanf(loc, L"Port_#%4u.Hub_#%4u", port, bus) != 2 || !*bus || !*port)
        return -1;
    return 0;
}

/* First present interface of `guid` on device `instance_id` (or any device if NULL). */
static int interface_path(const WCHAR *instance_id, const GUID *guid, WCHAR *out, ULONG cch)
{
    ULONG len = 0;
    if (CM_Get_Device_Interface_List_SizeW(&len, (LPGUID)guid, (DEVINSTID_W)instance_id,
                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        len <= 1 || len > cch)
        return -1;
    if (CM_Get_Device_Interface_ListW((LPGUID)guid, (DEVINSTID_W)instance_id, out, len,
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS)
        return -1;
    return 0;
}

static int is_hub(const WCHAR *instance_id)
{
    WCHAR path[512];
    return interface_path(instance_id, &GUID_DEVINTERFACE_USB_HUB, path, 512) == 0;
}

static HANDLE open_parent_hub(DEVINST dn)
{
    DEVINST parent;
    WCHAR pid[MAX_DEVICE_ID_LEN], path[1024];
    if (CM_Get_Parent(&parent, dn, 0) != CR_SUCCESS ||
        CM_Get_Device_IDW(parent, pid, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
        interface_path(pid, &GUID_DEVINTERFACE_USB_HUB, path, 1024))
        return INVALID_HANDLE_VALUE;
    return CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

/* Unplug/replug the device's hub port so it re-enumerates (needs admin). */
static void cycle_port(DEVINST dn, unsigned port)
{
    HANDLE hub = open_parent_hub(dn);
    USB_CYCLE_PORT_PARAMS p;
    DWORD n;
    if (hub == INVALID_HANDLE_VALUE) {
        LOG("cycle port %u: cannot open parent hub", port);
        return;
    }
    memset(&p, 0, sizeof p);
    p.ConnectionIndex = port;
    if (!DeviceIoControl(hub, IOCTL_USB_HUB_CYCLE_PORT, &p, sizeof p, &p, sizeof p, &n, NULL))
        LOG("cycle port %u failed: %lu", port, GetLastError());
    CloseHandle(hub);
}

/* Fill USB/IP device info from the parent hub's view of the port. */
static int hub_query(DEVINST dn, unsigned port, struct usbip_usb_device *info, struct usbip_usb_interface *ifs,
                     uint8_t *dev_desc, uint8_t cfg[4096], uint16_t *cfg_len)
{
    uint8_t buf[sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 64 * sizeof(USB_PIPE_INFO)];
    USB_NODE_CONNECTION_INFORMATION_EX *ci = (void *)buf;
    USB_NODE_CONNECTION_INFORMATION_EX_V2 v2;
    uint8_t rq[12 + 4096];
    DWORD n;
    HANDLE hub = open_parent_hub(dn);

    if (hub == INVALID_HANDLE_VALUE)
        return -1;
    memset(buf, 0, sizeof buf);
    ci->ConnectionIndex = port;
    if (!DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX, buf, sizeof buf, buf, sizeof buf, &n, NULL) ||
        ci->ConnectionStatus != DeviceConnected) {
        CloseHandle(hub);
        return -1;
    }
    switch (ci->Speed) {
    case UsbLowSpeed: info->speed = USBIP_SPEED_LOW; break;
    case UsbFullSpeed: info->speed = USBIP_SPEED_FULL; break;
    case UsbHighSpeed: info->speed = USBIP_SPEED_HIGH; break;
    default: info->speed = USBIP_SPEED_SUPER; break;
    }
    memset(&v2, 0, sizeof v2);
    v2.ConnectionIndex = port;
    v2.Length = sizeof v2;
    v2.SupportedUsbProtocols.Usb110 = 1;
    v2.SupportedUsbProtocols.Usb200 = 1;
    v2.SupportedUsbProtocols.Usb300 = 1;
    if (DeviceIoControl(hub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2, &v2, sizeof v2, &v2, sizeof v2, &n, NULL) &&
        v2.SupportedUsbProtocols.Usb300 &&
        (v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher || v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher))
        info->speed = USBIP_SPEED_SUPER; /* vhci_hcd has no SUPER_PLUS before Linux 6.12 */

    _Static_assert(sizeof ci->DeviceDescriptor == 18, "USB_DEVICE_DESCRIPTOR");
    memcpy(dev_desc, &ci->DeviceDescriptor, 18);
    info->idVendor = ci->DeviceDescriptor.idVendor;
    info->idProduct = ci->DeviceDescriptor.idProduct;
    info->bcdDevice = ci->DeviceDescriptor.bcdDevice;
    info->bDeviceClass = ci->DeviceDescriptor.bDeviceClass;
    info->bDeviceSubClass = ci->DeviceDescriptor.bDeviceSubClass;
    info->bDeviceProtocol = ci->DeviceDescriptor.bDeviceProtocol;
    info->bNumConfigurations = ci->DeviceDescriptor.bNumConfigurations;
    info->bConfigurationValue = ci->CurrentConfigurationValue;
    info->bNumInterfaces = 0;

    /* The configuration descriptor, for the fast path; its interface classes go
     * into the USB/IP device list, informational only. */
    for (int pass = 0; pass < 2; pass++) {
        uint16_t want = pass == 0 ? 9 : (uint16_t)(rq[12 + 2] | rq[12 + 3] << 8);
        if (pass == 1 && (want < 9 || want > 4096))
            break;
        memset(rq, 0, sizeof rq);
        *(ULONG *)rq = port;
        rq[4] = 0x80, rq[5] = 6, rq[6] = 0, rq[7] = 2; /* GET_DESCRIPTOR(CONFIGURATION, 0) */
        rq[10] = (uint8_t)want, rq[11] = (uint8_t)(want >> 8);
        if (!DeviceIoControl(hub, IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, rq, 12 + want, rq, 12 + want, &n, NULL) ||
            n < 12 + 9)
            break;
        if (pass == 1) {
            uint8_t *d = rq + 12, *end = rq + n;
            *cfg_len = (uint16_t)(n - 12);
            memcpy(cfg, d, *cfg_len);
            while (d + 2 <= end && d[0] >= 2 && d + d[0] <= end) {
                if (d[1] == 4 && d[0] >= 9 && d[3] == 0 && info->bNumInterfaces < 32) { /* alt 0 only */
                    ifs[info->bNumInterfaces].bInterfaceClass = d[5];
                    ifs[info->bNumInterfaces].bInterfaceSubClass = d[6];
                    ifs[info->bNumInterfaces].bInterfaceProtocol = d[7];
                    info->bNumInterfaces++;
                }
                d += d[0];
            }
        }
    }
    CloseHandle(hub);
    return 0;
}

/* A name the user recognizes: Windows' name when a vendor driver package
 * (oemNN.inf) supplied it, e.g. "Ettus Research LLC B200/B210"; otherwise the
 * product string the device reports, since inbox drivers use generic names
 * such as "USB Composite Device". */
static int device_name(DEVINST dn, WCHAR *out, ULONG cch)
{
    WCHAR inf[MAX_PATH];
    int vendor = !prop_string(dn, &DEVPKEY_Device_DriverInfPath, inf, MAX_PATH) && !_wcsnicmp(inf, L"oem", 3);

    if (vendor && !prop_string(dn, &DEVPKEY_Device_FriendlyName, out, cch))
        return 0;
    if (vendor && !prop_string(dn, &DEVPKEY_Device_DeviceDesc, out, cch))
        return 0;
    if (!prop_string(dn, &DEVPKEY_Device_BusReportedDeviceDesc, out, cch))
        return 0;
    if (!prop_string(dn, &DEVPKEY_Device_FriendlyName, out, cch))
        return 0;
    return prop_string(dn, &DEVPKEY_Device_DeviceDesc, out, cch);
}

/* ---- enumeration ----------------------------------------------------------------- */

typedef void (*device_cb)(const WCHAR *instance_id, DEVINST dn, unsigned bus, unsigned port, void *ctx);

static void for_each_usb_device(device_cb cb, void *ctx)
{
    ULONG len = 0;
    WCHAR *list, *id;

    if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS ||
        !(list = malloc(len * sizeof(WCHAR))))
        return;
    if (CM_Get_Device_ID_ListW(L"USB", list, len, CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) == CR_SUCCESS) {
        for (id = list; *id; id += wcslen(id) + 1) {
            DEVINST dn;
            unsigned bus, port;
            if (_wcsnicmp(id, L"USB\\VID_", 8) || wcsstr(id, L"&MI_") || !_wcsnicmp(id, VBOX_STUB_ID, wcslen(VBOX_STUB_ID)))
                continue; /* not a device node, a composite child, or a captured stub */
            if (CM_Locate_DevNodeW(&dn, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
                devnode_busid(dn, &bus, &port) || is_hub(id))
                continue;
            cb(id, dn, bus, port, ctx);
        }
    }
    free(list);
}

static device_t *new_device(const WCHAR *instance_id, DEVINST dn, unsigned bus, unsigned port);

struct list_ctx {
    device_t **out;
    int n, max;
};

static void list_cb(const WCHAR *id, DEVINST dn, unsigned bus, unsigned port, void *p)
{
    struct list_ctx *c = p;
    device_t *d;
    if (c->n < c->max && (d = new_device(id, dn, bus, port)))
        c->out[c->n++] = d;
}

int vbox_list(device_t **out, int max)
{
    struct list_ctx c = {out, 0, max};
    for_each_usb_device(list_cb, &c);
    return c.n;
}

struct find_ctx {
    const char *busid;
    device_t *found;
};

static void find_cb(const WCHAR *id, DEVINST dn, unsigned bus, unsigned port, void *p)
{
    struct find_ctx *c = p;
    char b[32];
    snprintf(b, sizeof b, "%u-%u", bus, port);
    if (!c->found && !strcmp(b, c->busid))
        c->found = new_device(id, dn, bus, port);
}

device_t *vbox_device_create(const char *busid)
{
    struct find_ctx c = {busid, NULL};
    for_each_usb_device(find_cb, &c);
    return c.found;
}

int vbox_available(void)
{
    HANDLE mon = CreateFileW(L"\\\\.\\VBoxUSBMon", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, 0, NULL);
    if (mon == INVALID_HANDLE_VALUE)
        return 0;
    CloseHandle(mon);
    return 1;
}

/* ---- VBoxUSB device I/O ---------------------------------------------------------- */

/* Synchronous IOCTL on the overlapped device handle, kept off the completion port. */
static BOOL vbox_ioctl(vbox_t *v, DWORD code, void *in, DWORD inlen, void *out, DWORD outlen, DWORD *ret)
{
    OVERLAPPED ov;
    DWORD n = 0;

    memset(&ov, 0, sizeof ov);
    ResetEvent(v->sync_event);
    ov.hEvent = (HANDLE)((ULONG_PTR)v->sync_event | 1); /* low bit set: no IOCP packet */
    if (!DeviceIoControl(v->h, code, in, inlen, out, outlen, &n, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING)
            return FALSE;
        WaitForSingleObject(v->sync_event, INFINITE);
        if (!GetOverlappedResult(v->h, &ov, &n, FALSE))
            return FALSE;
    }
    if (ret)
        *ret = n;
    return TRUE;
}

static int32_t xfer_errno(uint32_t e)
{
    switch (e) {
    case XERR_OK: return 0;
    case XERR_STALL: return -LNX_EPIPE;
    case XERR_DNR: return -LNX_ETIME;
    case XERR_CRC: return -LNX_EILSEQ;
    case XERR_NAC: return -LNX_EPROTO;
    case XERR_UNDERRUN: return -LNX_EREMOTEIO;
    case XERR_OVERRUN: return -LNX_EOVERFLOW;
    default: return -LNX_EPROTO;
    }
}

static int32_t win_errno(vbox_t *v, urb_t *u, DWORD err)
{
    if (err == ERROR_OPERATION_ABORTED)
        return -LNX_ECONNRESET;
    if (err == ERROR_DEVICE_NOT_CONNECTED || err == ERROR_NO_SUCH_DEVICE || err == ERROR_BAD_COMMAND ||
        err == ERROR_FILE_NOT_FOUND) {
        if (!InterlockedExchange(&v->gone, 1)) {
            LOG("device %u-%u went away (error %lu), ending session", v->bus, v->port, err);
            if (u->sess)
                session_abort(u->sess);
        }
        return -LNX_ENODEV;
    }
    {
        /* log the first occurrence of each other Win32 error, for diagnosis */
        static volatile LONG seen[64];
        if (err < 64 * 32 && !(InterlockedOr(&seen[err / 32], (LONG)(1u << (err % 32))) & (LONG)(1u << (err % 32))))
            LOG("device %u-%u: transfer failed with Win32 error %lu", v->bus, v->port, err);
    }
    return -LNX_EPROTO;
}

static void finalize_iso(vbox_t *v, urb_t *u, viso_t *vi)
{
    uint32_t actual = 0, dst = 0, src = 0;
    int errors = 0;

    for (int i = 0; i < u->number_of_packets; i++) {
        actual += u->iso[i].actual_length;
        errors += u->iso[i].status != 0;
    }
    if (u->dir_in && u->buf && actual != u->length) {
        /* USB/IP wants IN data packed: drop the gaps between short packets */
        for (int i = 0; i < u->number_of_packets; i++) {
            memmove(u->buf + dst, u->buf + src, u->iso[i].actual_length);
            dst += u->iso[i].actual_length;
            src += u->iso[i].length;
        }
    }
    u->status = 0;
    u->actual_length = actual;
    u->error_count = errors;
    InterlockedDecrement(&v->pending[epi_of(u->ep, u->dir_in)]);
    free(vi);
    session_complete(u);
}

/* A SEND_URB finished (err = Win32 error, 0 on success). */
static void finish(vbox_t *v, vreq_t *r, DWORD err)
{
    urb_t *u = r->urb;

    if (r->iso) {
        viso_t *vi = r->iso;
        for (uint32_t k = 0; k < r->su.num_iso; k++) {
            struct usbip_iso_packet_descriptor *p = &u->iso[r->iso_first + (int)k];
            p->actual_length = err ? 0 : r->su.iso[k].cb;
            p->status = (uint32_t)(err ? win_errno(v, u, err) : xfer_errno(r->su.iso[k].stat));
        }
        free(r);
        if (InterlockedDecrement(&vi->remaining) == 0)
            finalize_iso(v, u, vi);
        return;
    }

    if (err) {
        u->status = win_errno(v, u, err);
        u->actual_length = 0;
    } else {
        uint64_t len = r->su.len;
        if (r->su.type == XFER_MSG)
            len = len > 8 ? len - 8 : 0;
        if (len > u->length)
            len = u->length;
        u->status = xfer_errno(r->su.error);
        u->actual_length = (uint32_t)len;
        /* Hide remote wakeup so Linux does not try to arm it (as usbipd-win does). */
        if (r->su.type == XFER_MSG && u->setup[0] == 0x80 && u->setup[1] == 6 && u->setup[3] == 2 &&
            len >= 9 && u->buf[1] == 2)
            u->buf[7] &= (uint8_t)~0x20;
    }
    InterlockedDecrement(&v->pending[r->epi]);
    free(r);
    session_complete(u);
}

static void issue(vbox_t *v, vreq_t *r)
{
    DWORD n;
    if (DeviceIoControl(v->h, SUPUSB_IOCTL_SEND_URB, &r->su, sizeof r->su, &r->su, sizeof r->su, &n, &r->ov))
        finish(v, r, 0); /* completed inline; FILE_SKIP_COMPLETION_PORT_ON_SUCCESS: no IOCP packet */
    else if (GetLastError() != ERROR_IO_PENDING)
        finish(v, r, GetLastError());
}

static DWORD WINAPI completion_thread(LPVOID p)
{
    vbox_t *v = p;
    for (;;) {
        DWORD n;
        ULONG_PTR key;
        OVERLAPPED *ov = NULL;
        BOOL ok = GetQueuedCompletionStatus(v->iocp, &n, &key, &ov, INFINITE);
        if (!ov) {
            if (key == QUIT_KEY)
                return 0;
            continue;
        }
        finish(v, CONTAINING_RECORD(ov, vreq_t, ov), ok ? 0 : GetLastError());
    }
}

static void complete_now(urb_t *u, int32_t status)
{
    u->status = status;
    u->actual_length = 0;
    session_complete(u);
}

static void submit_iso(vbox_t *v, urb_t *u)
{
    uint32_t total = 0, off = 0;
    int np = u->number_of_packets, idx = 0, nreq = 0;
    viso_t *vi;

    for (int i = 0; i < np; i++) {
        if (u->iso[i].length > 0xFFFF) {
            complete_now(u, -LNX_EINVAL);
            return;
        }
        total += u->iso[i].length;
    }
    if (total != u->length || (u->dir_in && u->length && !urb_in_buffer(u))) {
        complete_now(u, -LNX_EINVAL);
        return;
    }
    /* VBoxUSB takes at most 8 packets per request, with 16-bit packet offsets. */
    for (int i = 0; i < np;) {
        uint32_t len = 0, k = 0;
        while (i < np && k < 8 && len <= 0xFFFF)
            len += u->iso[i++].length, k++;
        nreq++;
    }
    if (!(vi = calloc(1, sizeof *vi))) {
        complete_now(u, -LNX_ENOMEM);
        return;
    }
    vi->urb = u;
    vi->remaining = nreq;
    InterlockedIncrement(&v->pending[epi_of(u->ep, u->dir_in)]);
    while (idx < np) {
        vreq_t *r = calloc(1, sizeof *r);
        if (!r) { /* account for the packets we can no longer submit */
            for (; idx < np; idx++)
                u->iso[idx].status = (uint32_t)-LNX_ENOMEM;
            if (InterlockedDecrement(&vi->remaining) == 0)
                finalize_iso(v, u, vi);
            return;
        }
        r->urb = u;
        r->iso = vi;
        r->iso_first = idx;
        r->su.type = XFER_ISOC;
        r->su.ep = u->ep;
        r->su.dir = u->dir_in ? DIR_IN : DIR_OUT;
        r->su.buf = u->buf ? u->buf + off : NULL;
        while (idx < np && r->su.num_iso < 8 && r->su.len <= 0xFFFF) {
            r->su.iso[r->su.num_iso].cb = (uint16_t)u->iso[idx].length;
            r->su.iso[r->su.num_iso].off = (uint16_t)r->su.len;
            r->su.len += u->iso[idx].length;
            r->su.num_iso++;
            idx++;
        }
        off += (uint32_t)r->su.len;
        issue(v, r);
    }
}

static void vbox_submit(device_t *dev, urb_t *u)
{
    vbox_t *v = dev->priv;
    vreq_t *r;

    if (v->gone) {
        complete_now(u, -LNX_ENODEV);
        return;
    }
    if (u->ep == 0) {
        /* Requests that change driver state go through dedicated IOCTLs and finish
         * before the next request is read (as usbipd-win does). */
        uint8_t type = u->setup[0], req = u->setup[1];
        uint16_t wValue = (uint16_t)(u->setup[2] | u->setup[3] << 8);
        if (type == 0x00 && req == 0x09) { /* SET_CONFIGURATION */
            uint8_t cfg = u->setup[2];
            complete_now(u, vbox_ioctl(v, SUPUSB_IOCTL_USB_SET_CONFIG, &cfg, 1, NULL, 0, NULL) ? 0 : -LNX_EPIPE);
            return;
        }
        if (type == 0x01 && req == 0x0B) { /* SET_INTERFACE */
            uint8_t si[2] = {u->setup[4], u->setup[2]};
            complete_now(u, vbox_ioctl(v, SUPUSB_IOCTL_USB_SELECT_INTERFACE, si, 2, NULL, 0, NULL) ? 0 : -LNX_EPIPE);
            return;
        }
        if (type == 0x02 && req == 0x01 && wValue == 0) { /* CLEAR_FEATURE(ENDPOINT_HALT) */
            uint8_t ep = u->setup[4];
            complete_now(u, vbox_ioctl(v, SUPUSB_IOCTL_USB_CLEAR_ENDPOINT, &ep, 1, NULL, 0, NULL) ? 0 : -LNX_EPIPE);
            return;
        }
    } else if (u->number_of_packets > 0) {
        submit_iso(v, u);
        return;
    }

    if (!(r = calloc(1, sizeof *r))) {
        complete_now(u, -LNX_ENOMEM);
        return;
    }
    r->urb = u;
    r->epi = epi_of(u->ep, u->dir_in);
    r->su.ep = u->ep;
    r->su.dir = u->dir_in ? DIR_IN : DIR_OUT;
    if (u->ep == 0) {
        /* control: VBoxUSB wants the setup packet in front of the data */
        uint8_t *b = malloc(8 + (size_t)u->length);
        if (!b) {
            free(r);
            complete_now(u, -LNX_ENOMEM);
            return;
        }
        memcpy(b, u->setup, 8);
        if (!u->dir_in && u->length)
            memcpy(b + 8, u->buf, u->length);
        if (u->buf_owned)
            free(u->buf);
        u->buf = b + 8;
        u->buf_owned = 0;
        u->buf_alloc = b;
        r->su.type = XFER_MSG;
        r->su.buf = b;
        r->su.len = 8 + (uint64_t)u->length;
    } else {
        if (u->dir_in && u->length && !urb_in_buffer(u)) {
            free(r);
            complete_now(u, -LNX_ENOMEM);
            return;
        }
        r->su.type = u->interval == 0 ? XFER_BULK : XFER_INTR;
        r->su.buf = u->buf;
        r->su.len = u->length;
    }
    if (u->dir_in && !(u->flags & URB_SHORT_NOT_OK))
        r->su.flags = USBSUP_FLAG_SHORT_OK;
    InterlockedIncrement(&v->pending[r->epi]);
    issue(v, r);
}

/* VBoxUSB cannot cancel one URB, only abort an endpoint. Linux unlinks every
 * pending URB of an endpoint in a row, so abort once all of them have been
 * unlinked (usbipd-win's holdoff strategy) to avoid killing live URBs. */
static void vbox_cancel(device_t *dev, uint32_t ep, int dir_in, uint32_t seqnum)
{
    vbox_t *v = dev->priv;
    int i = epi_of(ep, dir_in);
    LONG pend = v->pending[i];

    (void)seqnum;
    if (pend <= 0) {
        v->holdoff[i] = 0;
        return;
    }
    if (++v->holdoff[i] >= pend) {
        uint8_t raw = (uint8_t)(ep | (dir_in ? 0x80 : 0));
        vbox_ioctl(v, SUPUSB_IOCTL_USB_ABORT_ENDPOINT, &raw, 1, NULL, 0, NULL);
        v->holdoff[i] = 0;
    }
}

/* The captured device left the bus: unplugged, or re-enumerating by itself
 * (a B210 after its firmware load). End the session now instead of when the
 * next transfer fails, so the client drops the old device before the new one
 * shows up; otherwise UHD finds the stale device and gives up. */
static DWORD CALLBACK removal_cb(HCMNOTIFICATION h, PVOID ctx, CM_NOTIFY_ACTION action,
                                 PCM_NOTIFY_EVENT_DATA data, DWORD size)
{
    device_t *dev = ctx;
    vbox_t *v = dev->priv;

    (void)h, (void)data, (void)size;
    if ((action == CM_NOTIFY_ACTION_DEVICEREMOVEPENDING || action == CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE) &&
        !InterlockedExchange(&v->gone, 1)) {
        LOG("device %s left the bus, ending session", dev->info.busid);
        shutdown(dev->conn, SD_BOTH);
    }
    return ERROR_SUCCESS;
}

static void watch_removal(device_t *dev)
{
    vbox_t *v = dev->priv;
    CM_NOTIFY_FILTER f;
    CONFIGRET cr;

    memset(&f, 0, sizeof f);
    f.cbSize = sizeof f;
    f.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    f.u.DeviceHandle.hTarget = v->h;
    cr = CM_Register_Notification(&f, dev, removal_cb, &v->notify);
    if (cr != CR_SUCCESS) {
        v->notify = NULL;
        LOG("%s: no removal notifications (CONFIGRET %lu); unplugs show up on the next transfer", dev->info.busid,
            (unsigned long)cr);
    }
}

/* Waits for a running callback to return; never call from the callback itself. */
static void unwatch_removal(vbox_t *v)
{
    if (v->notify) {
        CM_Unregister_Notification(v->notify);
        v->notify = NULL;
    }
}

static void vbox_detach(device_t *dev)
{
    vbox_t *v = dev->priv;
    unwatch_removal(v); /* the session is over; dev->conn is about to be closed */
    for (int i = 0; i < 32; i++) {
        if (v->pending[i] > 0) {
            uint8_t raw = (uint8_t)((i & 0xF) | (i & 16 ? 0x80 : 0));
            vbox_ioctl(v, SUPUSB_IOCTL_USB_ABORT_ENDPOINT, &raw, 1, NULL, 0, NULL);
        }
    }
}

/* ---- capture / release -------------------------------------------------------------- */

/* The device at our bus ID that exposes a VBoxUSB interface: either the
 * VBoxUSBMon stub (VID_80EE&PID_CAFE) or a device force-bound to VBoxUSB. */
static int find_stub(vbox_t *v, WCHAR *path, ULONG cch)
{
    ULONG len = 0;
    WCHAR *list, *id;
    int found = -1;

    if (CM_Get_Device_ID_List_SizeW(&len, L"USB", CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS ||
        !(list = malloc(len * sizeof(WCHAR))))
        return -1;
    if (CM_Get_Device_ID_ListW(L"USB", list, len, CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) == CR_SUCCESS) {
        for (id = list; *id && found; id += wcslen(id) + 1) {
            DEVINST dn;
            unsigned bus, port;
            if (wcsstr(id, L"&MI_") || CM_Locate_DevNodeW(&dn, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
                devnode_busid(dn, &bus, &port) || bus != v->bus || port != v->port ||
                interface_path(id, &GUID_CLASS_VBOXUSB, path, cch))
                continue;
            wcsncpy(v->stub_id, id, MAX_DEVICE_ID_LEN - 1);
            found = 0;
        }
    }
    free(list);
    return found;
}

static int remove_subtree(DEVINST dn, const char *what)
{
    PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
    WCHAR name[MAX_PATH] = L"";
    CONFIGRET cr = CM_Query_And_Remove_SubTreeW(dn, &veto, name, MAX_PATH, CM_REMOVE_NO_RESTART | CM_REMOVE_UI_NOT_OK);
    if (cr == CR_REMOVE_VETOED) {
        LOG("%s: Windows is using the device (veto %d: %ls)", what, (int)veto, name);
        return ST_DEV_BUSY;
    }
    if (cr != CR_SUCCESS) {
        LOG("%s: CM_Query_And_Remove_SubTree failed (CONFIGRET %lu)%s", what, (unsigned long)cr,
            cr == CR_ACCESS_DENIED ? " - run the agent as administrator" : "");
        return ST_DEV_ERR;
    }
    return ST_OK;
}

static int add_filter(vbox_t *v, const struct usbip_usb_device *info)
{
    usbsup_version_t ver;
    usbfilter_t f;
    usbsup_fltaddout_t out;
    DWORD n;

    v->mon = CreateFileW(L"\\\\.\\VBoxUSBMon", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                         OPEN_EXISTING, 0, NULL);
    if (v->mon == INVALID_HANDLE_VALUE) {
        LOG("cannot open VBoxUSBMon (error %lu): is usbipd-win installed?", GetLastError());
        return -1;
    }
    if (!DeviceIoControl(v->mon, SUPUSBFLT_IOCTL_GET_VERSION, NULL, 0, &ver, sizeof ver, &n, NULL) ||
        ver.major != USBMON_MAJOR_VERSION) {
        LOG("unsupported VBoxUSBMon version %u.%u", ver.major, ver.minor);
        return -1;
    }
    memset(&f, 0, sizeof f);
    f.magic = USBFILTER_MAGIC;
    f.type = USBFILTER_TYPE_CAPTURE;
    for (int i = 0; i < FLT_END; i++)
        f.fields[i].match = USBFILTER_MATCH_IGNORE;
#define EXACT(idx, val) (f.fields[idx].match = USBFILTER_MATCH_NUM_EXACT, f.fields[idx].value = (uint16_t)(val))
    EXACT(FLT_VENDOR, info->idVendor);
    EXACT(FLT_PRODUCT, info->idProduct);
    EXACT(FLT_REV, info->bcdDevice);
    EXACT(FLT_CLASS, info->bDeviceClass);
    EXACT(FLT_SUBCLASS, info->bDeviceSubClass);
    EXACT(FLT_PROTOCOL, info->bDeviceProtocol);
    EXACT(FLT_PORT, v->port);
#undef EXACT
    if (!DeviceIoControl(v->mon, SUPUSBFLT_IOCTL_ADD_FILTER, &f, sizeof f, &out, sizeof out, &n, NULL) || out.rc != 0) {
        LOG("VBoxUSBMon ADD_FILTER failed (rc %d, error %lu)", out.rc, GetLastError());
        return -1;
    }
    v->filter_id = out.id;
    return 0;
}

static void remove_filter(vbox_t *v)
{
    DWORD n;
    int32_t rc = 0;
    if (v->mon == INVALID_HANDLE_VALUE)
        return;
    if (v->filter_id)
        DeviceIoControl(v->mon, SUPUSBFLT_IOCTL_REMOVE_FILTER, &v->filter_id, sizeof v->filter_id, &rc, sizeof rc, &n, NULL);
    CloseHandle(v->mon); /* also drops any filter still owned by this handle */
    v->mon = INVALID_HANDLE_VALUE;
    v->filter_id = 0;
}

/* Bring a removed devnode back by unplugging/replugging its port. */
static void restart(DEVINST dn, unsigned port)
{
    Sleep(100); /* some devices (e.g. SanDisk) need to settle after a driver switch */
    cycle_port(dn, port);
    CM_Setup_DevNode(dn, CM_SETUP_DEVNODE_READY);
}

static int claim(vbox_t *v, const WCHAR *path)
{
    usbsup_version_t ver;
    uint8_t getdev[sizeof(void *)] = {0}, claimdev[2] = {0};
    DWORD n;

    v->h = CreateFileW(path, FILE_READ_DATA | FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (v->h == INVALID_HANDLE_VALUE) {
        LOG("open VBoxUSB device failed: %lu", GetLastError());
        return -1;
    }
    SetFileCompletionNotificationModes(v->h, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
    if (!vbox_ioctl(v, SUPUSB_IOCTL_GET_VERSION, NULL, 0, &ver, sizeof ver, &n) || ver.major != USBDRV_MAJOR_VERSION) {
        LOG("unsupported VBoxUSB version %u.%u", ver.major, ver.minor);
        return -1;
    }
    /* GET_DEVICE primes the driver's speed cache; in and out must be the same size. */
    vbox_ioctl(v, SUPUSB_IOCTL_GET_DEVICE, getdev, sizeof getdev, getdev, sizeof getdev, &n);
    if (!vbox_ioctl(v, SUPUSB_IOCTL_USB_CLAIM_DEVICE, claimdev, sizeof claimdev, claimdev, sizeof claimdev, &n) ||
        !claimdev[1]) {
        LOG("VBoxUSB claim failed");
        return -1;
    }
    v->iocp = CreateIoCompletionPort(v->h, NULL, 0, 1);
    if (!v->iocp)
        return -1;
    v->thread = CreateThread(NULL, 0, completion_thread, v, 0, NULL);
    if (!v->thread)
        return -1;
    SetThreadPriority(v->thread, THREAD_PRIORITY_TIME_CRITICAL);
    return 0;
}

static void unclaim(vbox_t *v)
{
    unwatch_removal(v);
    if (v->thread) {
        PostQueuedCompletionStatus(v->iocp, 0, QUIT_KEY, NULL);
        WaitForSingleObject(v->thread, INFINITE);
        CloseHandle(v->thread);
        v->thread = NULL;
    }
    if (v->h != INVALID_HANDLE_VALUE) {
        CloseHandle(v->h);
        v->h = INVALID_HANDLE_VALUE;
    }
    if (v->iocp) {
        CloseHandle(v->iocp);
        v->iocp = NULL;
    }
}

/* Give the device back to its Windows driver. */
static void release(vbox_t *v)
{
    DEVINST dn;
    unclaim(v);
    if (v->gone) {
        /* Unplugged, or re-enumerating by itself (e.g. a B210 after firmware
         * load): don't cycle the port under it, just drop the capture filter. */
        remove_filter(v);
        v->stub_id[0] = 0;
        return;
    }
    if (v->stub_id[0] && CM_Locate_DevNodeW(&dn, v->stub_id, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
        remove_subtree(dn, "release");
        remove_filter(v);
        restart(dn, v->port);
    } else {
        remove_filter(v);
        if (CM_Locate_DevNodeW(&dn, v->instance_id, CM_LOCATE_DEVNODE_PHANTOM) == CR_SUCCESS)
            restart(dn, v->port);
    }
    v->stub_id[0] = 0;
}

static int vbox_open(device_t *dev)
{
    vbox_t *v = dev->priv;
    WCHAR path[1024];
    DEVINST dn;
    int st;

    DWORD t0 = GetTickCount();

    if (CM_Locate_DevNodeW(&dn, v->instance_id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return ST_NODEV;
    v->gone = 0;
    LOG("capture %s: unloading Windows driver", dev->info.busid);
    st = remove_subtree(dn, dev->info.busid);
    if (st != ST_OK)
        return st;
    if (add_filter(v, &dev->info)) {
        remove_filter(v);
        restart(dn, v->port);
        return ST_DEV_ERR;
    }
    LOG("capture %s: filter added, re-enumerating", dev->info.busid);
    restart(dn, v->port);

    /* wait for the device to come back on VBoxUSB */
    for (int i = 0; i < 100; i++) {
        if (find_stub(v, path, 1024) == 0)
            break;
        Sleep(100);
    }
    if (!v->stub_id[0]) {
        LOG("capture %s: did not re-enumerate on VBoxUSB within 10 s", dev->info.busid);
        release(v);
        return ST_DEV_ERR;
    }
    if (claim(v, path)) {
        release(v);
        return ST_DEV_ERR;
    }
    LOG("capture %s: claimed on VBoxUSB in %lu ms (%ls)", dev->info.busid, GetTickCount() - t0, v->stub_id);
    memset((void *)v->pending, 0, sizeof v->pending);
    memset(v->holdoff, 0, sizeof v->holdoff);
    watch_removal(dev); /* last: its callback may set v->gone from now on */
    return ST_OK;
}

static void vbox_close(device_t *dev)
{
    vbox_t *v = dev->priv;
    release(v);
    CloseHandle(v->sync_event);
    free(v);
    free(dev);
}

static const struct device_ops vbox_ops = {vbox_open, vbox_submit, vbox_cancel, vbox_detach, vbox_close};

static device_t *new_device(const WCHAR *instance_id, DEVINST dn, unsigned bus, unsigned port)
{
    device_t *d = calloc(1, sizeof *d);
    vbox_t *v = calloc(1, sizeof *v);
    WCHAR name[128];

    if (!d || !v)
        goto fail;
    if (hub_query(dn, port, &d->info, d->ifs, d->dev_desc, d->cfg_desc, &d->cfg_len))
        goto fail;
    if (device_name(dn, name, 128) || !WideCharToMultiByte(CP_UTF8, 0, name, -1, d->desc, sizeof d->desc, NULL, NULL))
        d->desc[0] = 0;
    for (char *c = d->desc; *c; c++) /* the device picks its product string: keep it to one line */
        if ((unsigned char)*c < 0x20)
            *c = ' ';
    wcsncpy(v->instance_id, instance_id, MAX_DEVICE_ID_LEN - 1);
    v->bus = bus;
    v->port = port;
    v->mon = INVALID_HANDLE_VALUE;
    v->h = INVALID_HANDLE_VALUE;
    v->sync_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    d->ops = &vbox_ops;
    d->priv = v;
    WideCharToMultiByte(CP_UTF8, 0, instance_id, -1, d->info.path, sizeof d->info.path - 1, NULL, NULL);
    snprintf(d->info.busid, sizeof d->info.busid, "%u-%u", bus, port);
    d->info.busnum = bus;
    d->info.devnum = port;
    return d;
fail:
    free(d);
    free(v);
    return NULL;
}

void vbox_device_free(device_t *d)
{
    vbox_t *v = d->priv;
    if (v)
        CloseHandle(v->sync_event);
    free(v);
    free(d);
}
