/*
 * Agent core: exports USB devices to WSL2 with the USB/IP protocol over a
 * Hyper-V socket (no TCP/IP, no firewall rules). The console agent (main.c)
 * and the GUI (gui.c) are front ends to it.
 *
 * Only allowlisted devices are offered: attaching unloads the device's Windows
 * driver, so a stray attach must never be able to take the keyboard away.
 * Real devices are captured through usbipd-win's VBoxUSB drivers and need the
 * agent to run as administrator.
 */
#include "core.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef AF_HYPERV
#define AF_HYPERV 34
#endif
#define HV_PROTOCOL_RAW 1

typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV;

void (*agent_log_hook)(const char *line);
void (*agent_change_hook)(void);

static device_t *g_emu; /* emulated test device, if enabled */

static CRITICAL_SECTION g_lock; /* g_allow, g_attached and g_vmid */
static agent_allowlist_t g_allow;
static char g_vmid[40]; /* VM the listener serves, as WSL names its objects */
static struct {
    char busid[32]; /* empty: free slot */
    uint16_t vid, pid;
    unsigned speed;
    char desc[128];
    SOCKET conn;    /* open until the slot is freed */
    int ending;     /* shut down because the allowlist dropped it */
    int fast;       /* fast path session */
} g_attached[AGENT_MAX_DEVICES];

static volatile LONG g_active; /* open connections */
static volatile LONG g_last_activity;


/* ---- logging ---------------------------------------------------------------------- */

void logf_(const char *fmt, ...)
{
    SYSTEMTIME t;
    va_list ap;
    char line[1024];
    int n;

    GetLocalTime(&t);
    n = snprintf(line, sizeof line, "%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond,
                 t.wMilliseconds);
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", line);
    if (agent_log_hook)
        agent_log_hook(line);
}

/* ---- allowlist and attach bookkeeping --------------------------------------------- */

int agent_parse_id(const char *s, uint16_t *vid, uint16_t *pid)
{
    unsigned v, p = AGENT_ANY_PID;
    if (sscanf(s, "%4x:%4x", &v, &p) < 1 || (strchr(s, ':') && strchr(s, '*') == NULL && p == AGENT_ANY_PID))
        return -1;
    *vid = (uint16_t)v;
    *pid = (uint16_t)p;
    return 0;
}

int agent_id_matches(uint16_t vid, uint16_t pid, uint16_t dev_vid, uint16_t dev_pid)
{
    return vid == dev_vid && (pid == dev_pid || pid == AGENT_ANY_PID);
}

/* Caller holds g_lock. */
static int allowed(uint16_t vid, uint16_t pid, const char *busid)
{
    if (g_allow.all)
        return 1;
    for (int i = 0; i < g_allow.nids; i++)
        if (agent_id_matches(g_allow.ids[i].vid, g_allow.ids[i].pid, vid, pid))
            return 1;
    for (int i = 0; i < g_allow.nbusids; i++)
        if (!strcmp(g_allow.busids[i], busid))
            return 1;
    return 0;
}

static int device_allowed(const device_t *d)
{
    return allowed(d->info.idVendor, d->info.idProduct, d->info.busid);
}

int agent_allowed(const device_t *d)
{
    int ok;
    EnterCriticalSection(&g_lock);
    ok = device_allowed(d);
    LeaveCriticalSection(&g_lock);
    return ok;
}

void agent_set_allowlist(const agent_allowlist_t *a)
{
    EnterCriticalSection(&g_lock);
    g_allow = *a;
    for (int i = 0; i < AGENT_MAX_DEVICES; i++) {
        if (!g_attached[i].busid[0] || g_attached[i].ending ||
            allowed(g_attached[i].vid, g_attached[i].pid, g_attached[i].busid))
            continue;
        LOG("%s is no longer allowed, ending its session", g_attached[i].busid);
        g_attached[i].ending = 1;
        shutdown(g_attached[i].conn, SD_BOTH); /* the session's recv fails and it releases the device */
    }
    LeaveCriticalSection(&g_lock);
}

int agent_attach_begin(const device_t *d, SOCKET conn, int fast)
{
    int free_slot = -1, st = ST_NA;
    EnterCriticalSection(&g_lock);
    if (device_allowed(d)) {
        for (int i = 0; i < AGENT_MAX_DEVICES; i++) {
            if (!strcmp(g_attached[i].busid, d->info.busid)) {
                free_slot = -2;
                break;
            }
            if (!g_attached[i].busid[0] && free_slot == -1)
                free_slot = i;
        }
        st = ST_DEV_BUSY;
        if (free_slot >= 0) {
            snprintf(g_attached[free_slot].busid, sizeof g_attached[free_slot].busid, "%s", d->info.busid);
            g_attached[free_slot].vid = d->info.idVendor;
            g_attached[free_slot].pid = d->info.idProduct;
            g_attached[free_slot].speed = d->info.speed;
            snprintf(g_attached[free_slot].desc, sizeof g_attached[free_slot].desc, "%s", d->desc);
            g_attached[free_slot].conn = conn;
            g_attached[free_slot].ending = 0;
            g_attached[free_slot].fast = fast;
            st = ST_OK;
        }
    }
    LeaveCriticalSection(&g_lock);
    if (st == ST_OK && agent_change_hook)
        agent_change_hook();
    return st;
}

void agent_attach_end(const char *busid)
{
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < AGENT_MAX_DEVICES; i++)
        if (!strcmp(g_attached[i].busid, busid))
            g_attached[i].busid[0] = 0;
    LeaveCriticalSection(&g_lock);
    if (agent_change_hook)
        agent_change_hook();
}

int agent_sessions(agent_session_info_t *out, int max)
{
    int n = 0;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < AGENT_MAX_DEVICES && n < max; i++) {
        if (!g_attached[i].busid[0])
            continue;
        memcpy(out[n].busid, g_attached[i].busid, sizeof out[n].busid);
        out[n].vid = g_attached[i].vid;
        out[n].pid = g_attached[i].pid;
        out[n].speed = g_attached[i].speed;
        out[n].fast = g_attached[i].fast;
        memcpy(out[n].desc, g_attached[i].desc, sizeof out[n].desc);
        n++;
    }
    LeaveCriticalSection(&g_lock);
    return n;
}

/* ---- operation phase (OP_REQ_DEVLIST / OP_REQ_IMPORT) ----------------------------- */

static int recv_exact(SOCKET s, void *p, size_t n)
{
    char *c = p;
    while (n) {
        int k = recv(s, c, (int)n, 0);
        if (k <= 0)
            return -1;
        c += k;
        n -= (size_t)k;
    }
    return 0;
}

static int send_exact(SOCKET s, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        int k = send(s, c, (int)n, 0);
        if (k <= 0)
            return -1;
        c += k;
        n -= (size_t)k;
    }
    return 0;
}

static void device_to_wire(const struct usbip_usb_device *h, struct usbip_usb_device *w)
{
    *w = *h;
    w->busnum = htonl(h->busnum);
    w->devnum = htonl(h->devnum);
    w->speed = htonl(h->speed);
    w->idVendor = htons(h->idVendor);
    w->idProduct = htons(h->idProduct);
    w->bcdDevice = htons(h->bcdDevice);
}

static int send_device(SOCKET s, const device_t *d, int with_interfaces)
{
    struct usbip_usb_device w;
    device_to_wire(&d->info, &w);
    if (send_exact(s, &w, sizeof w))
        return -1;
    return with_interfaces ? send_exact(s, d->ifs, d->info.bNumInterfaces * sizeof(struct usbip_usb_interface)) : 0;
}

static void op_devlist(SOCKET s)
{
    struct op_common rep = {htons(USBIP_VERSION), htons(OP_REP_DEVLIST), 0};
    device_t *found[AGENT_MAX_DEVICES], *list[AGENT_MAX_DEVICES + 1];
    int nfound = vbox_list(found, AGENT_MAX_DEVICES), n = 0;
    uint32_t count;

    EnterCriticalSection(&g_lock);
    if (g_emu && device_allowed(g_emu))
        list[n++] = g_emu;
    for (int i = 0; i < nfound; i++)
        if (device_allowed(found[i]))
            list[n++] = found[i];
    LeaveCriticalSection(&g_lock);
    count = htonl((uint32_t)n);
    if (send_exact(s, &rep, sizeof rep) == 0 && send_exact(s, &count, sizeof count) == 0)
        for (int i = 0; i < n; i++)
            if (send_device(s, list[i], 1))
                break;
    for (int i = 0; i < nfound; i++)
        vbox_device_free(found[i]);
}

static void op_import(SOCKET s)
{
    struct op_common rep = {htons(USBIP_VERSION), htons(OP_REP_IMPORT), 0};
    char busid[32];
    device_t *d;
    int st;

    if (recv_exact(s, busid, sizeof busid))
        return;
    busid[sizeof busid - 1] = 0;

    d = g_emu && !strcmp(busid, g_emu->info.busid) ? g_emu : vbox_device_create(busid);
    if (!d) {
        LOG("import %s refused: no such device", busid);
        rep.status = htonl(ST_NODEV);
        send_exact(s, &rep, sizeof rep);
        return;
    }
    st = agent_attach_begin(d, s, 0);
    if (st != ST_OK) {
        LOG("import %s refused: %s", busid, st == ST_NA ? "not in the allowlist" : "already attached");
        if (d != g_emu)
            vbox_device_free(d);
        rep.status = htonl((uint32_t)st);
        send_exact(s, &rep, sizeof rep);
        return;
    }
    d->conn = s;
    st = d->ops->open(d);
    if (st != ST_OK) {
        LOG("import %s failed (status %d)", busid, st);
        if (d != g_emu)
            vbox_device_free(d);
        agent_attach_end(busid);
        rep.status = htonl((uint32_t)st);
        send_exact(s, &rep, sizeof rep);
        return;
    }
    if (send_exact(s, &rep, sizeof rep) == 0 && send_device(s, d, 0) == 0) {
        LOG("attached %s (%04x:%04x)", busid, d->info.idVendor, d->info.idProduct);
        if (session_run(s, d) != 0) {
            LOG("%s: leaving device captured; outstanding transfers never completed", busid);
            agent_attach_end(busid);
            return;
        }
    }
    d->ops->close(d);
    agent_attach_end(busid);
    LOG("released %s", busid);
}

/* A drop-in libusb in WSL announces a shared section; serve it until it disconnects. */
static void op_fastpath(SOCKET s)
{
    struct op_common rep = {htons(USBIP_VERSION), htons(OP_REP_FASTPATH), 0};
    fp_hello_t hello;
    fp_session_t *fs;

    if (recv_exact(s, &hello, sizeof hello))
        return;
    fs = fastpath_open(s, &hello);
    rep.status = htonl(fs ? ST_OK : ST_ERROR);
    send_exact(s, &rep, sizeof rep);
    if (fs)
        fastpath_serve(fs); /* also notices if the reply could not be sent */
}

static DWORD WINAPI conn_thread(LPVOID p)
{
    SOCKET s = (SOCKET)(uintptr_t)p;
    struct op_common req;

    InterlockedIncrement(&g_active);
    if (recv_exact(s, &req, sizeof req) == 0) {
        uint16_t code = ntohs(req.code);
        if (code == OP_REQ_DEVLIST)
            op_devlist(s);
        else if (code == OP_REQ_IMPORT)
            op_import(s);
        else if (code == OP_REQ_FASTPATH)
            op_fastpath(s);
        else
            LOG("unknown request 0x%04x", code);
    }
    closesocket(s);
    InterlockedExchange(&g_last_activity, (LONG)GetTickCount());
    InterlockedDecrement(&g_active);
    return 0;
}

/* ---- Hyper-V socket listener ------------------------------------------------------ */

static int parse_guid(const char *str, GUID *g)
{
    unsigned d1, d2, d3, b[8];
    if (*str == '{')
        str++;
    if (sscanf(str, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2],
               &b[3], &b[4], &b[5], &b[6], &b[7]) != 11)
        return -1;
    g->Data1 = d1;
    g->Data2 = (USHORT)d2;
    g->Data3 = (USHORT)d3;
    for (int i = 0; i < 8; i++)
        g->Data4[i] = (UCHAR)b[i];
    return 0;
}

SOCKET agent_listen(const char *vmid, unsigned port)
{
    SOCKADDR_HV a;
    SOCKET s;

    memset(&a, 0, sizeof a);
    a.Family = AF_HYPERV;
    if (parse_guid(vmid, &a.VmId)) {
        LOG("bad VM id '%s'", vmid);
        return INVALID_SOCKET;
    }
    /* Linux vsock port N maps to service GUID N-facb-11e6-bd58-64006a7986d3 */
    a.ServiceId.Data1 = port;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    memcpy(a.ServiceId.Data4, "\xbd\x58\x64\x00\x6a\x79\x86\xd3", 8);

    s = socket(AF_HYPERV, SOCK_STREAM, HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) {
        LOG("hvsocket: socket() failed: %d", WSAGetLastError());
        return INVALID_SOCKET;
    }
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 16)) {
        LOG("hvsocket: bind/listen on vsock port %u failed: %d", port, WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    EnterCriticalSection(&g_lock);
    snprintf(g_vmid, sizeof g_vmid, "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", (unsigned long)a.VmId.Data1,
             a.VmId.Data2, a.VmId.Data3, a.VmId.Data4[0], a.VmId.Data4[1], a.VmId.Data4[2], a.VmId.Data4[3],
             a.VmId.Data4[4], a.VmId.Data4[5], a.VmId.Data4[6], a.VmId.Data4[7]);
    LeaveCriticalSection(&g_lock);
    return s;
}

int agent_serve(SOCKET ls)
{
    for (;;) {
        SOCKET c = accept(ls, NULL, NULL);
        HANDLE t;
        if (c == INVALID_SOCKET)
            return WSAGetLastError();
        t = CreateThread(NULL, 0, conn_thread, (LPVOID)(uintptr_t)c, 0, NULL);
        if (t)
            CloseHandle(t);
        else
            closesocket(c);
    }
}

/* ---- setup ------------------------------------------------------------------------ */

int agent_init(void)
{
    WSADATA wsa;

    setvbuf(stderr, NULL, _IONBF, 0);
    InitializeCriticalSection(&g_lock);
    InterlockedExchange(&g_last_activity, (LONG)GetTickCount());
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) {
        LOG("WSAStartup failed");
        return -1;
    }
    return 0;
}

const device_t *agent_enable_emulation(void)
{
    g_emu = emu_device_create("emu-1");
    return g_emu;
}

device_t *agent_emulated(void)
{
    return g_emu;
}

void agent_vm_id(char out[40])
{
    EnterCriticalSection(&g_lock);
    memcpy(out, g_vmid, 40);
    LeaveCriticalSection(&g_lock);
}

DWORD agent_idle_ms(void)
{
    return g_active ? 0 : GetTickCount() - (DWORD)g_last_activity;
}

int agent_is_elevated(void)
{
    HANDLE tok;
    TOKEN_ELEVATION e = {0};
    DWORD n;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return 0;
    GetTokenInformation(tok, TokenElevation, &e, sizeof e, &n);
    CloseHandle(tok);
    return e.TokenIsElevated != 0;
}
