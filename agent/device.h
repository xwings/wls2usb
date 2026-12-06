/*
 * Interface between a USB/IP session and a device backend.
 *
 * The session parses CMD_SUBMIT into a urb_t and calls ops->submit(). The
 * backend completes it (possibly later, on another thread) by filling the
 * result fields and calling session_complete() exactly once. The session sends
 * replies in submission order per endpoint, whatever order completions arrive in.
 * The fast path (fastpath.c) submits URBs of its own: they carry no session and
 * an owner_complete function that session_complete() hands them to.
 */
#ifndef WSL2USB_DEVICE_H
#define WSL2USB_DEVICE_H

#include <winsock2.h>
#include <windows.h>
#include <stdint.h>

#include "../common/usbip_proto.h"

/* Linux errno values carried in USB/IP status fields (negated on the wire). */
#define LNX_ENOENT     2
#define LNX_ENOMEM     12
#define LNX_ENODEV     19
#define LNX_EINVAL     22
#define LNX_EPIPE      32
#define LNX_ETIME      62
#define LNX_EPROTO     71
#define LNX_EILSEQ     84
#define LNX_EOVERFLOW  75
#define LNX_ECONNRESET 104
#define LNX_ESHUTDOWN  108
#define LNX_EREMOTEIO  121

/* Linux URB transfer_flags that matter to a backend. */
#define URB_SHORT_NOT_OK 0x0001
#define URB_ZERO_PACKET  0x0040

/* OP_REP_IMPORT status codes */
#define ST_OK       0
#define ST_NA       1
#define ST_DEV_BUSY 2
#define ST_DEV_ERR  3
#define ST_NODEV    4
#define ST_ERROR    5

typedef struct session session_t;
typedef struct device device_t;
typedef struct urb urb_t;

struct urb {
    /* request, host byte order */
    uint32_t seqnum;
    uint32_t ep;      /* endpoint number 0..15 */
    int dir_in;       /* 1 = device to host */
    uint32_t flags;   /* Linux URB_* flags */
    uint32_t length;  /* transfer_buffer_length */
    int32_t start_frame;
    int32_t number_of_packets; /* raw value from the client; > 0 only for iso */
    int32_t interval;          /* 0 for bulk/control */
    uint8_t setup[8];
    uint8_t *buf;       /* OUT: payload from the client. IN: data for the reply. */
    int buf_owned;      /* free(buf) with the URB */
    void *buf_alloc;    /* if set, freed instead of buf (buf points inside it) */
    struct usbip_iso_packet_descriptor *iso; /* iso only, host byte order */

    /* result, filled by the backend before session_complete() */
    int32_t status;     /* 0 or negative Linux errno */
    uint32_t actual_length;
    int32_t error_count;

    /* session bookkeeping */
    session_t *sess;                    /* NULL for fast path URBs */
    void (*owner_complete)(urb_t *urb); /* set: completes a URB that has no session */
    uint32_t unlink_seqnum; /* set once the client asked to unlink this URB */
    int done;               /* completed, waiting for earlier URBs on its endpoint */
    urb_t *hnext;           /* in-flight hash chain */
    urb_t *qnext;           /* per-endpoint reply queue */
};

struct device_ops {
    /* Prepare for a session (e.g. capture from Windows). Returns an ST_* code. */
    int (*open)(device_t *dev);
    /* Start a transfer; must lead to exactly one session_complete(urb). */
    void (*submit)(device_t *dev, urb_t *urb);
    /* Client unlinked URB `seqnum` on (ep, dir). Best effort; the URB still
     * completes via session_complete(). Called from the session's reader
     * thread without session locks held. */
    void (*cancel)(device_t *dev, uint32_t ep, int dir_in, uint32_t seqnum);
    /* Session ending: abort everything outstanding (completions still follow). */
    void (*detach)(device_t *dev);
    /* All URBs have completed: release the device and free backend state. */
    void (*close)(device_t *dev);
};

struct device {
    const struct device_ops *ops;
    struct usbip_usb_device info; /* host byte order */
    struct usbip_usb_interface ifs[32];
    char desc[128];      /* human-readable name for the GUI, UTF-8; may be empty */
    uint8_t dev_desc[18]; /* USB device descriptor, for the fast path's device list */
    uint8_t cfg_desc[4096]; /* configuration descriptor 0, cfg_len bytes (0: unknown), likewise */
    uint16_t cfg_len;
    /* Client connection, set before open() and valid until close() returns.
     * shutdown() on it ends the session from any thread. */
    SOCKET conn;
    void *priv;
};

/* Session side, implemented in session.c */
void session_complete(urb_t *urb);
uint8_t *urb_in_buffer(urb_t *urb); /* allocate an IN buffer of urb->length bytes */
void session_abort(session_t *s);   /* end the session, e.g. device unplugged */
/* Runs the URB phase until the client disconnects. Returns 0 once every URB
 * has completed (safe to call ops->close), -1 if some never did. */
int session_run(SOCKET s, device_t *dev);

/* Backends */
device_t *emu_device_create(const char *busid);
int vbox_list(device_t **out, int max);            /* present devices (info only) */
device_t *vbox_device_create(const char *busid);   /* for import; NULL if absent */
void vbox_device_free(device_t *d);                /* free a device that was never opened */
int vbox_available(void);                          /* VBoxUSBMon driver present */
/* WinUSB backend (fast path): the device `listed` (from vbox_list) if Windows
 * runs it on WinUSB, else NULL. ops->close frees it, opened or not. */
device_t *winusb_device_create(const device_t *listed);

/* Logging, implemented in agent.c */
void logf_(const char *fmt, ...);
#define LOG(...) logf_(__VA_ARGS__)

#endif
