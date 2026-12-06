/*
 * Emulated SuperSpeed vendor-class device: one bulk OUT and one bulk IN
 * endpoint (EP1) that complete instantly. It measures the forwarding stack
 * itself (vhci_hcd + Hyper-V socket + agent, or the fast path) with no USB
 * hardware underneath. A second bulk IN endpoint (EP2) holds every transfer
 * until it is cancelled, so tests can exercise timeouts and cancellation.
 * VID:PID 1209:0001 is the pid.codes test ID.
 */
#include "device.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PATTERN_SIZE (8u << 20)
#define MAX_HELD 1024

static uint8_t *g_pattern; /* shared IN payload, filled once */

typedef struct {
    uint8_t config;
    CRITICAL_SECTION lock; /* held */
    urb_t *held[MAX_HELD]; /* EP2 IN transfers waiting to be cancelled */
    int nheld;
} emu_t;

static const uint8_t dev_desc[18] = {
    18, 1,            /* bLength, DEVICE */
    0x20, 0x03,       /* bcdUSB 3.20 */
    0xFF, 0x00, 0x00, /* vendor-specific class */
    9,                /* bMaxPacketSize0: 2^9 = 512 (SuperSpeed) */
    0x09, 0x12,       /* idVendor 0x1209 */
    0x01, 0x00,       /* idProduct 0x0001 */
    0x00, 0x01,       /* bcdDevice 1.00 */
    1, 2, 3,          /* iManufacturer, iProduct, iSerialNumber */
    1,                /* bNumConfigurations */
};

static const uint8_t cfg_desc[57] = {
    9, 2, 57, 0, 1, 1, 0, 0x80, 50,     /* config 1: one interface, 400 mA */
    9, 4, 0, 0, 3, 0xFF, 0x00, 0x00, 0, /* interface 0: three endpoints, vendor class */
    7, 5, 0x01, 0x02, 0x00, 0x04, 0,    /* EP1 OUT bulk, 1024 bytes */
    6, 0x30, 15, 0, 0, 0,               /* SuperSpeed companion: 16-packet bursts */
    7, 5, 0x81, 0x02, 0x00, 0x04, 0,    /* EP1 IN bulk, 1024 bytes */
    6, 0x30, 15, 0, 0, 0,
    7, 5, 0x82, 0x02, 0x00, 0x04, 0,    /* EP2 IN bulk: holds transfers until cancelled */
    6, 0x30, 0, 0, 0, 0,
};

static const uint8_t bos_desc[22] = {
    5, 0x0F, 22, 0, 2,                                /* BOS, two capabilities */
    7, 0x10, 0x02, 0x00, 0x00, 0x00, 0x00,            /* USB 2.0 extension, no LPM */
    10, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x01, 0, 0, 0, /* SuperSpeed; zero exit latency = no LPM */
};

static const char *const strings[] = {NULL, "wsl2usb", "Emulated loopback device", "0001"};

static size_t string_desc(unsigned idx, uint8_t *out)
{
    const char *str;
    size_t n;

    if (idx == 0) { /* supported languages: en-US */
        out[0] = 4, out[1] = 3, out[2] = 0x09, out[3] = 0x04;
        return 4;
    }
    if (idx >= sizeof strings / sizeof *strings)
        return 0;
    str = strings[idx];
    n = strlen(str);
    out[0] = (uint8_t)(2 + 2 * n);
    out[1] = 3;
    for (size_t i = 0; i < n; i++)
        out[2 + 2 * i] = (uint8_t)str[i], out[3 + 2 * i] = 0;
    return 2 + 2 * n;
}

static void emu_control(emu_t *e, urb_t *u)
{
    uint8_t type = u->setup[0], req = u->setup[1], tmp[64];
    unsigned wValue = u->setup[2] | u->setup[3] << 8;
    unsigned wLength = u->setup[6] | u->setup[7] << 8;
    const uint8_t *data = NULL;
    size_t n = 0;

    if ((type & 0x60) != 0) { /* class/vendor requests: none supported */
        u->status = -LNX_EPIPE;
        return;
    }
    switch (req) {
    case 0x06: /* GET_DESCRIPTOR */
        switch (wValue >> 8) {
        case 1: data = dev_desc, n = sizeof dev_desc; break;
        case 2: data = cfg_desc, n = sizeof cfg_desc; break;
        case 0x0F: data = bos_desc, n = sizeof bos_desc; break;
        case 3: n = string_desc(wValue & 0xFF, tmp), data = n ? tmp : NULL; break;
        }
        if (!data) {
            u->status = -LNX_EPIPE;
            return;
        }
        break;
    case 0x00: /* GET_STATUS */
        tmp[0] = tmp[1] = 0, data = tmp, n = 2;
        break;
    case 0x08: /* GET_CONFIGURATION */
        tmp[0] = e->config, data = tmp, n = 1;
        break;
    case 0x09: /* SET_CONFIGURATION */
        e->config = (uint8_t)wValue;
        break;
    case 0x0A: /* GET_INTERFACE */
        tmp[0] = 0, data = tmp, n = 1;
        break;
    case 0x0B: /* SET_INTERFACE: only alt 0 exists */
        if (wValue != 0) {
            u->status = -LNX_EPIPE;
            return;
        }
        break;
    case 0x01: /* CLEAR_FEATURE */
    case 0x03: /* SET_FEATURE */
    case 0x30: /* SET_SEL */
    case 0x31: /* SET_ISOCH_DELAY */
        break;
    default:
        u->status = -LNX_EPIPE;
        return;
    }
    if (u->dir_in && data) {
        if (n > wLength)
            n = wLength;
        if (n > u->length)
            n = u->length;
        if (n && !urb_in_buffer(u)) {
            u->status = -LNX_EPROTO;
            return;
        }
        memcpy(u->buf, data, n);
        u->actual_length = (uint32_t)n;
    } else if (!u->dir_in) {
        u->actual_length = u->length;
    }
}

static void emu_submit(device_t *dev, urb_t *u)
{
    emu_t *e = dev->priv;

    u->status = 0;
    u->actual_length = 0;
    if (u->ep == 2 && u->dir_in && u->number_of_packets <= 0) {
        EnterCriticalSection(&e->lock);
        if (e->nheld < MAX_HELD) {
            e->held[e->nheld++] = u; /* completes when cancelled */
            LeaveCriticalSection(&e->lock);
            return;
        }
        LeaveCriticalSection(&e->lock);
        u->status = -LNX_ENOMEM;
    } else if (u->ep == 0) {
        emu_control(dev->priv, u);
    } else if (u->ep == 1 && u->number_of_packets <= 0) {
        if (!u->dir_in) {
            u->actual_length = u->length;
        } else if (u->length <= PATTERN_SIZE) {
            u->buf = g_pattern; /* not owned: shared read-only payload */
            u->buf_owned = 0;
            u->actual_length = u->length;
        } else if (urb_in_buffer(u)) {
            memset(u->buf, 0xA5, u->length);
            u->actual_length = u->length;
        } else {
            u->status = -LNX_EPROTO;
        }
    } else {
        u->status = -LNX_EPIPE;
    }
    session_complete(u);
}

static int emu_open(device_t *dev)
{
    ((emu_t *)dev->priv)->config = 0;
    return ST_OK;
}

/* Take held URB `seqnum` (any if all) off the EP2 list and complete it as cancelled. */
static int emu_release_held(emu_t *e, int all, uint32_t seqnum)
{
    urb_t *u = NULL;

    EnterCriticalSection(&e->lock);
    for (int i = 0; i < e->nheld; i++) {
        if (all || e->held[i]->seqnum == seqnum) {
            u = e->held[i];
            e->held[i] = e->held[--e->nheld];
            break;
        }
    }
    LeaveCriticalSection(&e->lock);
    if (!u)
        return 0;
    u->status = -LNX_ECONNRESET;
    session_complete(u);
    return 1;
}

static void emu_cancel(device_t *dev, uint32_t ep, int dir_in, uint32_t seqnum)
{
    if (ep == 2 && dir_in) /* the other endpoints complete inside submit */
        emu_release_held(dev->priv, 0, seqnum);
}

static void emu_detach(device_t *dev)
{
    while (emu_release_held(dev->priv, 1, 0))
        ;
}

static void emu_close(device_t *dev)
{
    (void)dev; /* the emulated device is a singleton that outlives sessions */
}

static const struct device_ops emu_ops = {emu_open, emu_submit, emu_cancel, emu_detach, emu_close};

device_t *emu_device_create(const char *busid)
{
    device_t *d = calloc(1, sizeof *d);
    emu_t *e = calloc(1, sizeof *e);

    if (!g_pattern && (g_pattern = malloc(PATTERN_SIZE)))
        for (uint32_t i = 0; i < PATTERN_SIZE; i++)
            g_pattern[i] = (uint8_t)(i * 7 + (i >> 8));
    if (!d || !e || !g_pattern) {
        free(d), free(e);
        return NULL;
    }
    InitializeCriticalSection(&e->lock);
    d->ops = &emu_ops;
    d->priv = e;
    snprintf(d->info.path, sizeof d->info.path, "/wsl2usb/emulated/%s", busid);
    snprintf(d->info.busid, sizeof d->info.busid, "%s", busid);
    snprintf(d->desc, sizeof d->desc, "%s", strings[2]);
    memcpy(d->dev_desc, dev_desc, sizeof dev_desc);
    memcpy(d->cfg_desc, cfg_desc, sizeof cfg_desc);
    d->cfg_len = sizeof cfg_desc;
    d->info.busnum = 1;
    d->info.devnum = 1;
    d->info.speed = USBIP_SPEED_SUPER;
    d->info.idVendor = 0x1209;
    d->info.idProduct = 0x0001;
    d->info.bcdDevice = 0x0100;
    d->info.bDeviceClass = 0xFF;
    d->info.bConfigurationValue = 1;
    d->info.bNumConfigurations = 1;
    d->info.bNumInterfaces = 1;
    d->ifs[0].bInterfaceClass = 0xFF;
    return d;
}
