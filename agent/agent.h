/*
 * Agent core shared by the console agent (main.c) and the GUI (gui.c): the
 * allowlist, the USB/IP operation phase, the table of attached devices and
 * the Hyper-V socket listener.
 */
#ifndef WSL2USB_AGENT_H
#define WSL2USB_AGENT_H

#include "device.h"

#define AGENT_MAX_DEVICES 64
#define AGENT_MAX_ALLOW 64

/* Which devices WSL may list and import. */
typedef struct {
    int all;
    int nids, nbusids;
    struct {
        uint16_t vid, pid; /* pid AGENT_ANY_PID matches every product of vid */
    } ids[AGENT_MAX_ALLOW];
    char busids[AGENT_MAX_ALLOW][32];
} agent_allowlist_t;

#define AGENT_ANY_PID 0xFFFF

/* An attached device, as reported to the GUI. */
typedef struct {
    char busid[32];
    uint16_t vid, pid;
    unsigned speed; /* USBIP_SPEED_* */
    char desc[128];
    int fast;       /* opened through the fast path rather than USB/IP */
} agent_session_info_t;

/* Call once before anything else. Returns -1 if Winsock cannot start. */
int agent_init(void);
/* Create the emulated test device "emu-1" (NULL if out of memory). Like a real
 * device, WSL sees it only while the allowlist allows it. */
const device_t *agent_enable_emulation(void);
/* Replace the allowlist. Sessions of devices it no longer allows end. */
void agent_set_allowlist(const agent_allowlist_t *a);
/* "VID:PID", "VID:*" or "VID" (hex); 0 on success. */
int agent_parse_id(const char *s, uint16_t *vid, uint16_t *pid);
/* Whether the entry vid:pid (pid may be AGENT_ANY_PID) covers device dev_vid:dev_pid. */
int agent_id_matches(uint16_t vid, uint16_t pid, uint16_t dev_vid, uint16_t dev_pid);
/* Snapshot of the attached devices; returns how many were written. */
int agent_sessions(agent_session_info_t *out, int max);
/* Milliseconds since the last connection closed; 0 while any is open. */
DWORD agent_idle_ms(void);
int agent_is_elevated(void);

/* Listen on vsock port `port` of the VM whose ID is the string `vmid`. */
SOCKET agent_listen(const char *vmid, unsigned port);
/* Serve connections until accept() fails, e.g. because `ls` was closed from
 * another thread. Returns the Winsock error. */
int agent_serve(SOCKET ls);

/* Optional, set before agent_serve(). Called from any thread. */
extern void (*agent_log_hook)(const char *line);
extern void (*agent_change_hook)(void); /* a device was attached or released */

#endif
