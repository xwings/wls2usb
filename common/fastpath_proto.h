/*
 * Fast path wire format: libusb calls from WSL served by the Windows agent
 * through shared memory instead of USB/IP.
 *
 * The WSL side (linux/fastusb.c, a drop-in libusb-1.0.so.0) creates a section
 * on WSLg's shared-memory virtio-fs share (tag "wslg", see
 * ARCHITECTURE/bench.md), connects to the agent on the usual vsock port and
 * sends struct op_common {OP_REQ_FASTPATH} followed by struct fp_hello. The
 * agent opens the same section (Local\WSL\<VM ID>\wslg\<name>) and answers
 * OP_REP_FASTPATH. From then on requests and completions travel through two
 * rings in the section; the vsock connection only carries one-byte wake-ups
 * for a side that went to sleep, and closing it ends the session.
 *
 * Fields are in host byte order (both sides are x86-64). The WSL side is the
 * less trusted one: the agent copies every request out of the section before
 * checking it and never reads back the indices it owns.
 */
#ifndef WSL2USB_FASTPATH_PROTO_H
#define WSL2USB_FASTPATH_PROTO_H

#include <stdint.h>

#define OP_REQ_FASTPATH 0x80F0 /* followed by fp_hello_t */
#define OP_REP_FASTPATH 0x00F0 /* status 0: the agent serves the section */

#define FP_MAGIC 0x3170662d75327377ULL /* "w2u-fp1" */
#define FP_VERSION 2

#define FP_REQS 1024                /* request ring entries (power of two) */
#define FP_CPLS 4096                /* completion ring entries; also the most requests in flight */
#define FP_MAX_DEVICES 64
#define FP_MAX_TRANSFER (32u << 20)
#define FP_ARENA_SIZE (128u << 20)  /* transfer data, managed by the WSL side */
#define FP_SPIN_NS 100000           /* keep polling this long after the last activity */

#define FP_REQ_OFF 4096
#define FP_CPL_OFF (FP_REQ_OFF + FP_REQS * 64)
#define FP_DEV_OFF (FP_CPL_OFF + FP_CPLS * 32)
#define FP_CFG_SIZE 4096            /* configuration descriptor room per device table entry */
#define FP_CFG_OFF (FP_DEV_OFF + FP_MAX_DEVICES * 64)
#define FP_ARENA_OFF (1u << 20)
#define FP_SECTION_SIZE ((uint64_t)FP_ARENA_OFF + FP_ARENA_SIZE)

typedef struct {
    char name[64];  /* section name on the wslg share: [A-Za-z0-9._-], NUL-terminated */
    uint64_t size;  /* section size, at least FP_SECTION_SIZE */
} fp_hello_t;

typedef struct { /* one value per cache line */
    volatile uint64_t v;
    uint8_t pad[56];
} fp_line_t;

typedef struct {
    fp_line_t magic;        /* FP_MAGIC once WSL has initialised the section */
    fp_line_t version;      /* FP_VERSION */
    fp_line_t req_head;     /* requests published (WSL writes) */
    fp_line_t req_tail;     /* requests taken (Windows writes) */
    fp_line_t cpl_head;     /* completions published (Windows writes) */
    fp_line_t cpl_tail;     /* completions taken (WSL writes) */
    fp_line_t srv_sleeping; /* Windows waits for a wake-up byte (Windows writes) */
    fp_line_t cli_sleeping; /* WSL waits for a wake-up byte (WSL writes) */
} fp_ctl_t;

enum {
    FP_OP_LIST = 1, /* allowed devices -> device table and their configuration descriptors; value = count */
    FP_OP_OPEN,     /* busid -> value = handle */
    FP_OP_CLOSE,    /* handle; aborts its transfers first */
    FP_OP_CLAIM,    /* handle, arg = interface */
    FP_OP_RELEASE,  /* handle, arg = interface */
    FP_OP_RESET,    /* handle: abort its outstanding transfers */
    FP_OP_SUBMIT,   /* transfer; completes when the transfer does */
    FP_OP_CANCEL,   /* tag = the SUBMIT to cancel; no completion of its own */
};

/* Transfer types: the numbers of enum libusb_transfer_type. */
enum { FP_XFER_CONTROL = 0, FP_XFER_BULK = 2, FP_XFER_INTERRUPT = 3 };

#define FP_SHORT_NOT_OK 1 /* an IN transfer shorter than requested is an error */
#define FP_ZERO_PACKET 2  /* end an OUT transfer that fills its last packet with a zero-length packet */

typedef struct {
    uint32_t op;
    uint32_t handle;     /* from FP_OP_OPEN */
    uint64_t tag;        /* echoed in the completion */
    uint8_t endpoint;    /* bEndpointAddress, bit 7 = IN; control: 0x00 or 0x80 */
    uint8_t type;        /* FP_XFER_* */
    uint16_t arg;        /* interface number for CLAIM/RELEASE */
    uint32_t length;     /* data bytes; control: wLength */
    uint32_t timeout_ms; /* 0: none */
    uint32_t flags;      /* FP_SHORT_NOT_OK | FP_ZERO_PACKET */
    uint64_t data;       /* offset of the data in the arena */
    uint8_t setup[8];    /* control transfers */
    char busid[16];      /* FP_OP_OPEN */
} fp_req_t;

/* Completion status of transfers: the numbers of enum libusb_transfer_status. */
enum { FP_ST_COMPLETED = 0, FP_ST_ERROR, FP_ST_TIMED_OUT, FP_ST_CANCELLED, FP_ST_STALL, FP_ST_NO_DEVICE, FP_ST_OVERFLOW };

/* Results of the other operations: 0 or the numbers of enum libusb_error. */
#define FP_ERR_IO (-1)
#define FP_ERR_INVALID_PARAM (-2)
#define FP_ERR_ACCESS (-3)
#define FP_ERR_NO_DEVICE (-4)
#define FP_ERR_NOT_FOUND (-5)
#define FP_ERR_BUSY (-6)
#define FP_ERR_NO_MEM (-11)
#define FP_ERR_NOT_SUPPORTED (-12)

typedef struct {
    uint64_t tag;
    int32_t status;  /* FP_ST_* for transfers, 0 or FP_ERR_* otherwise */
    uint32_t actual; /* bytes transferred */
    uint64_t value;  /* FP_OP_OPEN: handle; FP_OP_LIST: device count */
    uint64_t reserved;
} fp_cpl_t;

typedef struct {
    char busid[16];
    uint8_t bus, port;
    uint8_t speed;    /* enum libusb_speed: 1 low, 2 full, 3 high, 4 super */
    uint8_t config;   /* bConfigurationValue of the active configuration; 0: unconfigured */
    uint8_t desc[18]; /* USB device descriptor */
    uint16_t cfg_len; /* bytes of configuration descriptor 0 at FP_CFG_OFF + entry * FP_CFG_SIZE; 0: none */
    uint8_t pad[24];
} fp_dev_t;

_Static_assert(sizeof(fp_hello_t) == 72, "fp_hello_t");
_Static_assert(sizeof(fp_ctl_t) == 512, "fp_ctl_t");
_Static_assert(sizeof(fp_req_t) == 64, "fp_req_t");
_Static_assert(sizeof(fp_cpl_t) == 32, "fp_cpl_t");
_Static_assert(sizeof(fp_dev_t) == 64, "fp_dev_t");
_Static_assert(FP_CFG_OFF == FP_DEV_OFF + FP_MAX_DEVICES * sizeof(fp_dev_t), "section layout");
_Static_assert(FP_CFG_OFF + FP_MAX_DEVICES * FP_CFG_SIZE <= FP_ARENA_OFF, "section layout");

static inline uint64_t fp_load(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void fp_store(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
/* Between "I am going to sleep" and re-checking the other side's index (and the
 * mirror image on the waking side): without a full fence a wake-up is lost. */
static inline void fp_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void fp_relax(void) { __builtin_ia32_pause(); }

#endif
