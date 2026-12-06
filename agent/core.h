/*
 * Agent internals shared by the core's modules (agent.c, fastpath.c). Front
 * ends (main.c, gui.c) use agent.h only.
 */
#ifndef WSL2USB_CORE_H
#define WSL2USB_CORE_H

#include "agent.h"
#include "../common/fastpath_proto.h"

/* Claim d's bus ID for a session on `conn` (fast: through the fast path).
 * ST_OK, ST_NA (not in the allowlist) or ST_DEV_BUSY (attached already). */
int agent_attach_begin(const device_t *d, SOCKET conn, int fast);
void agent_attach_end(const char *busid);
/* Whether the allowlist allows d. */
int agent_allowed(const device_t *d);
/* The emulated device, NULL unless enabled. */
device_t *agent_emulated(void);
/* ID of the VM the listener serves, upper case like WSL's object names; "" if none. */
void agent_vm_id(char out[40]);

/* fastpath.c: map the section a client announced (NULL if refused, logged),
 * then serve it until the client disconnects; serve frees the session. */
typedef struct fp_session fp_session_t;
fp_session_t *fastpath_open(SOCKET conn, const fp_hello_t *hello);
void fastpath_serve(fp_session_t *fs);

#endif
