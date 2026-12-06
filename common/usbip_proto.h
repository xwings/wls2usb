/*
 * USB/IP wire protocol (Linux Documentation/usb/usbip_protocol.rst).
 * Shared by the Windows agent and the WSL tools. All multi-byte fields are
 * big-endian on the wire; structs here are wire layout, converted at the edges.
 */
#ifndef WSL2USB_USBIP_PROTO_H
#define WSL2USB_USBIP_PROTO_H

#include <stdint.h>

#define USBIP_VERSION 0x0111

/* operation phase */
#define OP_REQ_DEVLIST 0x8005
#define OP_REP_DEVLIST 0x0005
#define OP_REQ_IMPORT  0x8003
#define OP_REP_IMPORT  0x0003

/* URB phase */
#define USBIP_CMD_SUBMIT 1
#define USBIP_CMD_UNLINK 2
#define USBIP_RET_SUBMIT 3
#define USBIP_RET_UNLINK 4

#define USBIP_DIR_OUT 0
#define USBIP_DIR_IN  1

/* Linux enum usb_device_speed; vhci_hcd accepts LOW..SUPER (not SUPER_PLUS) */
#define USBIP_SPEED_LOW   1
#define USBIP_SPEED_FULL  2
#define USBIP_SPEED_HIGH  3
#define USBIP_SPEED_SUPER 5

/* vsock port the agent listens on (Hyper-V service GUID 00000CA8-FACB-11E6-BD58-64006A7986D3) */
#define WSL2USB_VSOCK_PORT 3240

#pragma pack(push, 1)

struct op_common {
    uint16_t version;
    uint16_t code;
    uint32_t status;
};

struct usbip_usb_device {
    char path[256];
    char busid[32];
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bConfigurationValue;
    uint8_t bNumConfigurations;
    uint8_t bNumInterfaces;
};

struct usbip_usb_interface {
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t padding;
};

struct usbip_header_basic {
    uint32_t command;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
};

struct usbip_header_cmd_submit {
    uint32_t transfer_flags;
    int32_t transfer_buffer_length;
    int32_t start_frame;
    int32_t number_of_packets; /* > 0 only for isochronous URBs */
    int32_t interval;
    uint8_t setup[8];
};

struct usbip_header_ret_submit {
    int32_t status; /* 0 or negative Linux errno */
    int32_t actual_length;
    int32_t start_frame;
    int32_t number_of_packets;
    int32_t error_count;
};

struct usbip_header_cmd_unlink {
    uint32_t seqnum; /* seqnum of the URB to unlink */
};

struct usbip_header_ret_unlink {
    int32_t status; /* -ECONNRESET if cancelled, 0 if it had already completed */
};

struct usbip_header {
    struct usbip_header_basic base;
    union {
        struct usbip_header_cmd_submit cmd_submit;
        struct usbip_header_ret_submit ret_submit;
        struct usbip_header_cmd_unlink cmd_unlink;
        struct usbip_header_ret_unlink ret_unlink;
        uint8_t raw[28];
    } u;
};

struct usbip_iso_packet_descriptor {
    uint32_t offset;
    uint32_t length;
    uint32_t actual_length;
    uint32_t status;
};

#pragma pack(pop)

_Static_assert(sizeof(struct op_common) == 8, "op_common");
_Static_assert(sizeof(struct usbip_usb_device) == 312, "usbip_usb_device");
_Static_assert(sizeof(struct usbip_usb_interface) == 4, "usbip_usb_interface");
_Static_assert(sizeof(struct usbip_header) == 48, "usbip_header");
_Static_assert(sizeof(struct usbip_iso_packet_descriptor) == 16, "iso descriptor");

#endif
