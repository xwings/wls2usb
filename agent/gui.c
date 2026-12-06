/*
 * wsl2usb-gui: the Windows agent with a window for choosing which USB devices
 * WSL may use. A ticked device is offered to WSL, where libusb programs open
 * it through the fast path and `wsl2usb attach` or linux/autoattach.sh
 * attaches it over USB/IP; unticking ends its sessions and gives the device
 * back to Windows. Choices are kept by VID:PID, which survives replugs and
 * re-enumeration (a B210 changes bus ID when its firmware loads), in
 * HKLM\SOFTWARE\wsl2usb (see load_rules). `wsl2usb up` in WSL starts the GUI
 * (and keeps a copy with a Start menu entry); a second start shows the
 * running window instead.
 *
 *   wsl2usb-gui.exe [--vmid <wsl-vm-id>] [--emulate] [--no-elevate]
 *
 * WSL runs its VM as a Host Compute Service compute system owned by "WSL"
 * whose RuntimeId is the Hyper-V socket VM ID (microsoft/WSL WslCoreVm.cpp),
 * so the GUI looks it up there and follows it across WSL restarts. The lookup
 * needs administrator rights, like capturing devices does, so the GUI restarts
 * itself elevated (UAC) unless --no-elevate is given. --vmid skips the lookup;
 * --emulate adds the emulated test device to the list. agent/test/gui-smoke.sh
 * uses all three to test without hardware or UAC.
 */
#define UNICODE
#define _UNICODE
#include "agent.h"

#include <commctrl.h>
#include <computecore.h>
#include <dbt.h>
#include <shellapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

#ifndef HCS_E_ACCESS_DENIED
#define HCS_E_ACCESS_DENIED ((HRESULT)0x8037011BL)
#endif

#define WM_APP_LOG     (WM_APP + 1) /* lParam: malloc'd UTF-8 log line */
#define WM_APP_STATUS  (WM_APP + 2) /* lParam: malloc'd UTF-8 status line */
#define WM_APP_REFRESH (WM_APP + 3) /* a device was attached or released */
#define WM_APP_TOGGLE  (WM_APP + 4) /* wParam: VID << 16 | PID, lParam: ticked */

#define TIMER_REFRESH 1
#define TIMER_CLOSE   2

#define REFRESH_MS 200         /* coalesce bursts of device changes into one refresh */

#define LOG_LIMIT (512 * 1024) /* characters kept in the log pane */
#define WATCH_MS 2000          /* how often to look for the WSL VM */
#define RETRY_MS 10000         /* how soon to retry a VM we could not listen on */
#define CLOSE_MS 30000         /* longest wait for sessions to end on exit */

#define CONF_KEY   L"SOFTWARE\\wsl2usb"
#define CONF_VALUE L"Forward"
#define CONF_CHARS (AGENT_MAX_ALLOW * 128)

typedef struct {
    uint16_t vid, pid; /* pid AGENT_ANY_PID: every product (hand-edited files only) */
    char desc[96];
} rule_t;

typedef struct {
    char busid[32];
    uint16_t vid, pid;
    unsigned speed;
    char desc[128];
    int attached; /* in a WSL session */
    int fast;     /* the session is a fast path one */
    int input;    /* has a boot keyboard or mouse interface */
} row_t;

static HWND g_wnd, g_status, g_hint, g_list, g_log;
static HFONT g_font, g_bold, g_mono;
static int g_dpi = 96, g_line;
static char g_fixed_vmid[64];
static const device_t *g_emu;

static rule_t g_rules[AGENT_MAX_ALLOW];
static int g_nrules;
static row_t g_rows[2 * AGENT_MAX_DEVICES + 1];
static int g_nrows;
static int g_refreshing; /* ignore LVN_ITEMCHANGED while rebuilding the list */
static int g_refresh_due; /* TIMER_REFRESH is running */
static volatile int g_closing; /* set by the UI thread, read by the watch thread */
static DWORD g_close_start;

/* Hyper-V socket listener; only the watch thread touches these. */
static SOCKET g_ls = INVALID_SOCKET;
static HANDLE g_ls_thread;
static volatile LONG g_ls_closing;
static char g_ls_vmid[40];

#define S(x) MulDiv((x), g_dpi, 96)

/* ---- text helpers ----------------------------------------------------------------- */

static void post_text(UINT msg, const char *s)
{
    char *copy = _strdup(s);
    if (copy && !PostMessageW(g_wnd, msg, 0, (LPARAM)copy))
        free(copy);
}

static void set_text(HWND w, const char *utf8)
{
    WCHAR buf[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, buf, 1024))
        buf[0] = 0;
    SetWindowTextW(w, buf);
}

static void append_log(const char *line)
{
    WCHAR buf[1100];
    int n = MultiByteToWideChar(CP_UTF8, 0, line, -1, buf, 1096), len;

    if (n <= 0)
        return;
    wcscpy(buf + n - 1, L"\r\n");
    len = GetWindowTextLengthW(g_log);
    if (len > LOG_LIMIT) { /* drop the older half, from a line start */
        LRESULT half = SendMessageW(g_log, EM_GETLINECOUNT, 0, 0) / 2;
        SendMessageW(g_log, EM_SETSEL, 0, SendMessageW(g_log, EM_LINEINDEX, (WPARAM)half, 0));
        SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L"");
        len = GetWindowTextLengthW(g_log);
    }
    SendMessageW(g_log, EM_SETSEL, (WPARAM)len, len);
    SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)buf);
}

static void log_hook(const char *line)
{
    post_text(WM_APP_LOG, line);
}

static void change_hook(void)
{
    PostMessageW(g_wnd, WM_APP_REFRESH, 0, 0);
}

/* ---- forwarding choices ------------------------------------------------------------ */

static int forwarded(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < g_nrules; i++)
        if (agent_id_matches(g_rules[i].vid, g_rules[i].pid, vid, pid))
            return 1;
    return 0;
}

static void apply_rules(void)
{
    static agent_allowlist_t a;

    memset(&a, 0, sizeof a);
    for (int i = 0; i < g_nrules; i++) {
        a.ids[i].vid = g_rules[i].vid;
        a.ids[i].pid = g_rules[i].pid;
    }
    a.nids = g_nrules;
    agent_set_allowlist(&a);
}

/* Choices live in HKLM\SOFTWARE\wsl2usb, value Forward (REG_MULTI_SZ, one
 * "VID:PID name" per string; "VID:*" covers a whole vendor). HKLM because only
 * administrators may change which devices an elevated wsl2usb hands to WSL; any
 * program the user runs could rewrite a file in the user's profile. */
static void load_rules(void)
{
    static WCHAR buf[CONF_CHARS];
    DWORD size = sizeof buf;
    LSTATUS st = RegGetValueW(HKEY_LOCAL_MACHINE, CONF_KEY, CONF_VALUE, RRF_RT_REG_MULTI_SZ, NULL, buf, &size);

    if (st != ERROR_SUCCESS) {
        if (st != ERROR_FILE_NOT_FOUND) /* not found: nothing chosen yet */
            LOG("cannot read the saved choices (error %ld)", (long)st);
        return;
    }
    for (const WCHAR *w = buf; *w; w += wcslen(w) + 1) {
        char line[256], id[32];
        rule_t *r = &g_rules[g_nrules];
        int n = 0;

        if (g_nrules == AGENT_MAX_ALLOW || !WideCharToMultiByte(CP_UTF8, 0, w, -1, line, sizeof line, NULL, NULL) ||
            sscanf(line, "%31s%n", id, &n) != 1 || agent_parse_id(id, &r->vid, &r->pid)) {
            LOG("ignored saved choice '%ls'", w);
            continue;
        }
        snprintf(r->desc, sizeof r->desc, "%s", line + n + strspn(line + n, " "));
        g_nrules++;
    }
}

static void save_rules(void)
{
    static WCHAR buf[CONF_CHARS];
    WCHAR *w = buf;
    HKEY key;
    LSTATUS st;

    for (int i = 0; i < g_nrules; i++) {
        char line[160];
        int n = g_rules[i].pid == AGENT_ANY_PID ? snprintf(line, sizeof line, "%04x:*", g_rules[i].vid)
                                                 : snprintf(line, sizeof line, "%04x:%04x", g_rules[i].vid, g_rules[i].pid);
        snprintf(line + n, sizeof line - (size_t)n, "%s%s", g_rules[i].desc[0] ? " " : "", g_rules[i].desc);
        w += MultiByteToWideChar(CP_UTF8, 0, line, -1, w, (int)(buf + CONF_CHARS - 2 - w)); /* includes the NUL */
    }
    if (w == buf)
        *w++ = 0;
    *w++ = 0; /* REG_MULTI_SZ ends with an empty string */
    st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, CONF_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    if (st == ERROR_SUCCESS) {
        st = RegSetValueExW(key, CONF_VALUE, 0, REG_MULTI_SZ, (const BYTE *)buf, (DWORD)((w - buf) * sizeof *buf));
        RegCloseKey(key);
    }
    if (st != ERROR_SUCCESS)
        LOG("cannot save the choices in HKLM\\SOFTWARE\\wsl2usb (error %ld)%s", (long)st,
            st == ERROR_ACCESS_DENIED ? ": needs administrator rights" : "");
}

/* The user ticked (on) or unticked a device with this VID:PID. */
static void toggle(uint16_t vid, uint16_t pid, int on)
{
    char desc[128] = "", what[160];
    int input = 0;

    if (on == forwarded(vid, pid))
        return;
    for (int i = 0; i < g_nrows; i++) {
        if (g_rows[i].vid == vid && g_rows[i].pid == pid) {
            memcpy(desc, g_rows[i].desc, sizeof desc);
            input = g_rows[i].input;
            break;
        }
    }
    snprintf(what, sizeof what, "%04x:%04x%s%s", vid, pid, desc[0] ? " " : "", desc);
    if (on) {
        rule_t *r;
        if (input) {
            WCHAR msg[400], name[160];
            if (!MultiByteToWideChar(CP_UTF8, 0, what, -1, name, 160))
                name[0] = 0;
            _snwprintf(msg, 400,
                       L"%ls looks like a keyboard or mouse. While WSL uses it, it stops working in "
                       L"Windows.\n\nOffer it to WSL anyway?",
                       name);
            msg[399] = 0;
            if (MessageBoxW(g_wnd, msg, L"wsl2usb", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
        }
        if (g_nrules == AGENT_MAX_ALLOW) {
            LOG("cannot offer %s: already offering %d devices", what, g_nrules);
            return;
        }
        r = &g_rules[g_nrules++];
        r->vid = vid;
        r->pid = pid;
        snprintf(r->desc, sizeof r->desc, "%s", desc);
        LOG("offering %s to WSL", what);
    } else {
        int k = 0;
        for (int i = 0; i < g_nrules; i++)
            if (!agent_id_matches(g_rules[i].vid, g_rules[i].pid, vid, pid))
                g_rules[k++] = g_rules[i];
        g_nrules = k;
        LOG("no longer offering %s to WSL", what);
    }
    save_rules();
    apply_rules(); /* ends the sessions of devices no longer offered */
}

/* ---- device list ------------------------------------------------------------------ */

static const char *speed_name(unsigned s)
{
    switch (s) {
    case USBIP_SPEED_LOW: return "Low";
    case USBIP_SPEED_FULL: return "Full";
    case USBIP_SPEED_HIGH: return "High";
    case USBIP_SPEED_SUPER: return "Super";
    default: return "?";
    }
}

static int input_device(const device_t *d)
{
    for (int i = 0; i < d->info.bNumInterfaces && i < 32; i++)
        if (d->ifs[i].bInterfaceClass == 3 && d->ifs[i].bInterfaceSubClass == 1 &&
            (d->ifs[i].bInterfaceProtocol == 1 || d->ifs[i].bInterfaceProtocol == 2))
            return 1;
    return 0;
}

/* Bus IDs in numeric order, "emu-1" first. */
static int row_cmp(const void *a, const void *b)
{
    const row_t *x = a, *y = b;
    unsigned xb, xp, yb, yp;
    int xn = sscanf(x->busid, "%u-%u", &xb, &xp) == 2, yn = sscanf(y->busid, "%u-%u", &yb, &yp) == 2;

    if (xn != yn)
        return xn - yn;
    if (!xn)
        return strcmp(x->busid, y->busid);
    if (xb != yb)
        return xb < yb ? -1 : 1;
    return xp < yp ? -1 : xp > yp;
}

/* Attached devices (hidden from Windows while captured) plus present ones. */
static void collect_rows(void)
{
    agent_session_info_t s[AGENT_MAX_DEVICES];
    device_t *d[AGENT_MAX_DEVICES];
    int ns = agent_sessions(s, AGENT_MAX_DEVICES), nd = vbox_list(d, AGENT_MAX_DEVICES);

    g_nrows = 0;
    for (int i = 0; i < ns; i++) {
        row_t *r = &g_rows[g_nrows++];
        memset(r, 0, sizeof *r);
        memcpy(r->busid, s[i].busid, sizeof r->busid);
        r->vid = s[i].vid;
        r->pid = s[i].pid;
        r->speed = s[i].speed;
        memcpy(r->desc, s[i].desc, sizeof r->desc);
        r->attached = 1;
        r->fast = s[i].fast;
    }
    for (int i = 0; i < nd + (g_emu != NULL); i++) {
        const device_t *dev = i < nd ? d[i] : g_emu;
        row_t *r;
        int dup = 0;

        for (int j = 0; j < ns && !dup; j++)
            dup = !strcmp(g_rows[j].busid, dev->info.busid);
        if (dup)
            continue;
        r = &g_rows[g_nrows++];
        memset(r, 0, sizeof *r);
        snprintf(r->busid, sizeof r->busid, "%s", dev->info.busid);
        r->vid = dev->info.idVendor;
        r->pid = dev->info.idProduct;
        r->speed = dev->info.speed;
        memcpy(r->desc, dev->desc, sizeof r->desc);
        r->input = input_device(dev);
    }
    for (int i = 0; i < nd; i++)
        vbox_device_free(d[i]);
    qsort(g_rows, (size_t)g_nrows, sizeof *g_rows, row_cmp);
}

static void lv_sub(int item, int sub, const char *utf8)
{
    WCHAR buf[256];
    LVITEMW it;

    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, buf, 256))
        buf[0] = 0;
    memset(&it, 0, sizeof it);
    it.iSubItem = sub;
    it.pszText = buf;
    SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)item, (LPARAM)&it);
}

static void refresh_list(void);

/* Refresh REFRESH_MS after the first of a burst of changes. Restarting the timer
 * on every change would starve: a device that keeps failing to enumerate sends
 * DBT_DEVNODES_CHANGED for many seconds. */
static void schedule_refresh(void)
{
    if (!g_refresh_due) {
        g_refresh_due = 1;
        SetTimer(g_wnd, TIMER_REFRESH, REFRESH_MS, NULL);
    }
}

static void refresh_list(void)
{
    char sel[32] = "";
    int cur = (int)SendMessageW(g_list, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED);

    if (cur >= 0 && cur < g_nrows)
        memcpy(sel, g_rows[cur].busid, sizeof sel);
    collect_rows();
    g_refreshing = 1;
    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g_list, LVM_DELETEALLITEMS, 0, 0);
    for (int i = 0; i < g_nrows; i++) {
        const row_t *r = &g_rows[i];
        int fwd = forwarded(r->vid, r->pid);
        char vidpid[16];
        LVITEMW it;
        WCHAR busid[32];

        MultiByteToWideChar(CP_UTF8, 0, r->busid, -1, busid, 32);
        memset(&it, 0, sizeof it);
        it.mask = LVIF_TEXT;
        it.iItem = i;
        it.pszText = busid;
        SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
        snprintf(vidpid, sizeof vidpid, "%04x:%04x", r->vid, r->pid);
        lv_sub(i, 1, vidpid);
        lv_sub(i, 2, r->desc);
        lv_sub(i, 3, speed_name(r->speed));
        lv_sub(i, 4, !r->attached     ? (fwd ? "Offered to WSL" : "Windows")
                     : !fwd || g_closing ? "Returning to Windows"
                     : r->fast          ? "Attached to WSL (fast path)"
                                        : "Attached to WSL");
        ListView_SetCheckState(g_list, i, fwd);
        if (!strcmp(r->busid, sel))
            ListView_SetItemState(g_list, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    g_refreshing = 0;
}

/* ---- WSL VM lookup and the Hyper-V socket listener -------------------------------- */

/* End of the JSON object that starts at o (its closing brace), or NULL. */
static WCHAR *json_object_end(WCHAR *o)
{
    int depth = 0, in_str = 0;

    for (; *o; o++) {
        if (in_str) {
            if (*o == L'\\' && o[1])
                o++;
            else if (*o == L'"')
                in_str = 0;
        } else if (*o == L'"') {
            in_str = 1;
        } else if (*o == L'{') {
            depth++;
        } else if (*o == L'}' && --depth == 0) {
            return o;
        }
    }
    return NULL;
}

/* UTF-8 copy of the string value of the first `key` (with quotes) in obj. */
static int json_str(const WCHAR *obj, const WCHAR *key, char *out, int cap)
{
    const WCHAR *p = wcsstr(obj, key), *q;
    int k = 0;

    if (!p)
        return -1;
    for (p += wcslen(key); iswspace(*p); p++)
        ;
    if (*p++ != L':')
        return -1;
    while (iswspace(*p))
        p++;
    if (*p++ != L'"' || !(q = wcschr(p, L'"')))
        return -1;
    if (q > p && (k = WideCharToMultiByte(CP_UTF8, 0, p, (int)(q - p), out, cap - 1, NULL, NULL)) <= 0)
        return -1;
    out[k] = 0;
    return 0;
}

/* IDs of the running WSL VMs; -1 with *hr set if HCS cannot be queried. */
static int wsl_vms(char ids[][40], int max, HRESULT *hr)
{
    HCS_OPERATION op = HcsCreateOperation(NULL, NULL);
    PWSTR doc = NULL;
    WCHAR *o, *e;
    int n = 0;

    if (!op) {
        *hr = E_FAIL;
        return -1;
    }
    *hr = HcsEnumerateComputeSystems(NULL, op);
    if (SUCCEEDED(*hr))
        *hr = HcsWaitForOperationResult(op, 5000, &doc);
    HcsCloseOperation(op);
    if (FAILED(*hr) || !doc) {
        LocalFree(doc);
        return FAILED(*hr) ? -1 : 0;
    }
    /* doc is a JSON array of compute system Properties objects */
    for (o = wcschr(doc, L'{'); o && n < max && (e = json_object_end(o)); o = wcschr(e + 1, L'{')) {
        char owner[16], type[32];
        *e = 0; /* confine the key lookups to this object */
        if (!json_str(o, L"\"Owner\"", owner, sizeof owner) && !strcmp(owner, "WSL") &&
            !json_str(o, L"\"SystemType\"", type, sizeof type) && !strcmp(type, "VirtualMachine") &&
            !json_str(o, L"\"RuntimeId\"", ids[n], 40))
            CharUpperA(ids[n++]); /* as `wslinfo --vm-id` prints it */
    }
    LocalFree(doc);
    return n;
}

static DWORD WINAPI listen_thread(LPVOID p)
{
    int err = agent_serve((SOCKET)(uintptr_t)p);
    if (!g_ls_closing)
        LOG("accept failed: %d", err);
    return 0;
}

static int start_listening(const char *vmid)
{
    SOCKET ls = agent_listen(vmid, WSL2USB_VSOCK_PORT);

    if (ls == INVALID_SOCKET)
        return -1;
    g_ls_thread = CreateThread(NULL, 0, listen_thread, (LPVOID)(uintptr_t)ls, 0, NULL);
    if (!g_ls_thread) {
        closesocket(ls);
        return -1;
    }
    g_ls = ls;
    snprintf(g_ls_vmid, sizeof g_ls_vmid, "%s", vmid);
    LOG("listening on vsock port %u for WSL VM %s", WSL2USB_VSOCK_PORT, vmid);
    return 0;
}

static void stop_listening(void)
{
    InterlockedExchange(&g_ls_closing, 1);
    closesocket(g_ls); /* fails the blocked accept() */
    WaitForSingleObject(g_ls_thread, INFINITE);
    CloseHandle(g_ls_thread);
    InterlockedExchange(&g_ls_closing, 0);
    g_ls = INVALID_SOCKET;
    g_ls_thread = NULL;
    g_ls_vmid[0] = 0;
}

/* Keep a listener on the current WSL VM and report its state until closing. */
static DWORD WINAPI watch_thread(LPVOID p)
{
    char last[200] = "", failed[40] = "";
    DWORD failed_at = 0;

    (void)p;
    while (!g_closing) {
        char ids[8][40], status[200];
        HRESULT hr = S_OK;
        int n, i;

        if (g_fixed_vmid[0]) {
            snprintf(ids[0], sizeof ids[0], "%s", g_fixed_vmid);
            n = 1;
        } else {
            n = wsl_vms(ids, 8, &hr);
        }
        if (n >= 0) { /* on a failed lookup keep whatever listener we have */
            for (i = 0; i < n && _stricmp(ids[i], g_ls_vmid); i++)
                ;
            if (g_ls != INVALID_SOCKET && i == n)
                LOG("WSL VM %s is gone", g_ls_vmid);
            if (g_ls != INVALID_SOCKET && (i == n || WaitForSingleObject(g_ls_thread, 0) == WAIT_OBJECT_0))
                stop_listening();
            for (i = 0; g_ls == INVALID_SOCKET && i < n; i++) {
                if (!_stricmp(ids[i], failed) && GetTickCount() - failed_at < RETRY_MS)
                    continue;
                if (start_listening(ids[i])) {
                    snprintf(failed, sizeof failed, "%s", ids[i]);
                    failed_at = GetTickCount();
                }
            }
        }
        if (g_ls != INVALID_SOCKET)
            snprintf(status, sizeof status, "Serving WSL VM %s (vsock port %u)", g_ls_vmid, WSL2USB_VSOCK_PORT);
        else if (n < 0 && hr == HCS_E_ACCESS_DENIED)
            snprintf(status, sizeof status, "Cannot look up the WSL VM without administrator rights");
        else if (n < 0)
            snprintf(status, sizeof status, "Cannot look up the WSL VM (Host Compute Service error 0x%08lx)",
                     (unsigned long)hr);
        else if (n == 0)
            snprintf(status, sizeof status, "Waiting for WSL to start");
        else
            snprintf(status, sizeof status, "Cannot listen on the WSL VM; see the log below");
        if (strcmp(status, last)) {
            memcpy(last, status, sizeof last);
            post_text(WM_APP_STATUS, status);
        }
        Sleep(WATCH_MS);
    }
    return 0;
}

/* ---- window ----------------------------------------------------------------------- */

static void begin_close(void)
{
    static agent_allowlist_t none;
    agent_session_info_t s[AGENT_MAX_DEVICES];

    if (g_closing)
        return;
    if (agent_sessions(s, AGENT_MAX_DEVICES) &&
        MessageBoxW(g_wnd, L"Devices attached to WSL go back to Windows when wsl2usb closes.\n\nClose anyway?",
                    L"wsl2usb", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK)
        return;
    g_closing = 1;
    agent_set_allowlist(&none); /* ends every session; the saved choices stay */
    EnableWindow(g_list, FALSE);
    set_text(g_status, "Giving devices back to Windows...");
    g_close_start = GetTickCount();
    SetTimer(g_wnd, TIMER_CLOSE, 100, NULL);
}

static void create_controls(HWND h)
{
    static const struct {
        const WCHAR *name;
        int width;
    } cols[] = {{L"Bus ID", 80}, {L"VID:PID", 80}, {L"Device", 300}, {L"Speed", 60}, {L"State", 160}};
    HINSTANCE inst = GetModuleHandleW(NULL);
    NONCLIENTMETRICSW ncm;
    LOGFONTW lf;
    TEXTMETRICW tm;
    HDC dc;

    ncm.cbSize = sizeof ncm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    lf = ncm.lfMessageFont;
    lf.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&lf);
    lf = ncm.lfMessageFont;
    wcscpy(lf.lfFaceName, L"Consolas");
    g_mono = CreateFontIndirectW(&lf);
    dc = GetDC(h);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
    SelectObject(dc, g_font);
    GetTextMetricsW(dc, &tm);
    g_line = tm.tmHeight + tm.tmExternalLeading;
    ReleaseDC(h, dc);

    g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_NOPREFIX, 0, 0,
                               0, 0, h, NULL, inst, NULL);
    g_hint = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 0, 0, 0, 0, h,
                             NULL, inst, NULL);
    g_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                             0, 0, 0, 0, h, NULL, inst, NULL);
    SendMessageW(g_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    for (int i = 0; i < (int)(sizeof cols / sizeof *cols); i++) {
        LVCOLUMNW c;
        memset(&c, 0, sizeof c);
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = (WCHAR *)cols[i].name;
        c.cx = S(cols[i].width);
        SendMessageW(g_list, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&c);
    }
    g_log = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE | ES_READONLY |
                                ES_AUTOVSCROLL,
                            0, 0, 0, 0, h, NULL, inst, NULL);
    SendMessageW(g_log, EM_SETLIMITTEXT, 0, 0);
    SendMessageW(g_status, WM_SETFONT, (WPARAM)g_bold, FALSE);
    SendMessageW(g_hint, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_log, WM_SETFONT, (WPARAM)g_mono, FALSE);
}

static void layout(int w, int h)
{
    int m = S(10), y = m, width = w - 2 * m, list_h;

    MoveWindow(g_status, m, y, width, g_line, TRUE);
    y += g_line + S(4);
    MoveWindow(g_hint, m, y, width, 2 * g_line, TRUE);
    y += 2 * g_line + S(8);
    list_h = (h - y - m) * 3 / 5;
    MoveWindow(g_list, m, y, width, list_h, TRUE);
    y += list_h + S(8);
    MoveWindow(g_log, m, y, width, h - y - m, TRUE);
    SendMessageW(g_list, LVM_SETCOLUMNWIDTH, 4, LVSCW_AUTOSIZE_USEHEADER);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_wnd = h;
        create_controls(h);
        return 0;
    case WM_SIZE:
        layout(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO *)lp)->ptMinTrackSize.x = S(560);
        ((MINMAXINFO *)lp)->ptMinTrackSize.y = S(380);
        return 0;
    case WM_CTLCOLORSTATIC: /* labels and the read-only log on the window background */
        SetBkColor((HDC)wp, GetSysColor(COLOR_WINDOW));
        SetTextColor((HDC)wp, GetSysColor(COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DEVICECHANGE:
        if (wp == DBT_DEVNODES_CHANGED)
            schedule_refresh();
        return TRUE;
    case WM_APP_REFRESH:
        schedule_refresh();
        return 0;
    case WM_APP_TOGGLE:
        if (!g_closing) /* begin_close() emptied the allowlist; keep it empty */
            toggle((uint16_t)(wp >> 16), (uint16_t)wp, (int)lp);
        schedule_refresh(); /* also restores a declined tick */
        return 0;
    case WM_TIMER:
        if (wp == TIMER_REFRESH) {
            KillTimer(h, TIMER_REFRESH);
            g_refresh_due = 0;
            refresh_list();
        } else if (wp == TIMER_CLOSE) {
            agent_session_info_t s[AGENT_MAX_DEVICES];
            int n = agent_sessions(s, AGENT_MAX_DEVICES);
            if (n && GetTickCount() - g_close_start > CLOSE_MS)
                LOG("exiting with %d device(s) still attached", n);
            if (!n || GetTickCount() - g_close_start > CLOSE_MS)
                DestroyWindow(h);
        }
        return 0;
    case WM_APP_LOG:
        append_log((const char *)lp);
        free((void *)lp);
        return 0;
    case WM_APP_STATUS:
        if (!g_closing)
            set_text(g_status, (const char *)lp);
        free((void *)lp);
        return 0;
    case WM_NOTIFY: {
        NMLISTVIEW *nm = (NMLISTVIEW *)lp;
        if (nm->hdr.hwndFrom == g_list && nm->hdr.code == LVN_ITEMCHANGED && !g_refreshing &&
            (nm->uChanged & LVIF_STATE) && ((nm->uNewState ^ nm->uOldState) & LVIS_STATEIMAGEMASK) &&
            nm->iItem >= 0 && nm->iItem < g_nrows) {
            /* handled after the notification returns; rows are named by VID:PID because a
             * refresh may rebuild the list before then */
            const row_t *r = &g_rows[nm->iItem];
            PostMessageW(h, WM_APP_TOGGLE, (WPARAM)r->vid << 16 | r->pid,
                         (nm->uNewState & LVIS_STATEIMAGEMASK) == INDEXTOSTATEIMAGEMASK(2));
        }
        return 0;
    }
    case WM_CLOSE:
        begin_close();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Only one wsl2usb-gui can serve the VM: a second start shows the first one's window. */
static int show_running(void)
{
    HWND w = FindWindowW(L"wsl2usb", NULL);

    if (!w)
        return 0;
    if (IsIconic(w))
        ShowWindow(w, SW_RESTORE);
    SetForegroundWindow(w);
    return 1;
}

/* Start this program again with the same arguments through UAC. */
static int relaunch_elevated(int show)
{
    WCHAR exe[MAX_PATH];
    const WCHAR *args = GetCommandLineW();
    SHELLEXECUTEINFOW sei;

    if (!GetModuleFileNameW(NULL, exe, MAX_PATH))
        return -1;
    if (*args == L'"') { /* skip the program name */
        args = wcschr(args + 1, L'"');
        args = args ? args + 1 : L"";
    } else {
        args += wcscspn(args, L" \t");
    }
    args += wcsspn(args, L" \t");
    memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOZONECHECKS; /* no "Open File - Security Warning" for \\wsl.localhost paths */
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = args;
    sei.nShow = show;
    return ShellExecuteExW(&sei) ? 0 : -1;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmdline, int show)
{
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_LISTVIEW_CLASSES};
    WNDCLASSEXW wc;
    WCHAR **argv;
    HANDLE watch;
    MSG msg;
    char hint[400];
    int argc, emulate = 0, elevate = 1;

    (void)prev, (void)cmdline;
    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"--vmid") && i + 1 < argc) {
            WideCharToMultiByte(CP_UTF8, 0, argv[++i], -1, g_fixed_vmid, sizeof g_fixed_vmid - 1, NULL, NULL);
        } else if (!wcscmp(argv[i], L"--emulate")) {
            emulate = 1;
        } else if (!wcscmp(argv[i], L"--no-elevate")) {
            elevate = 0;
        } else {
            MessageBoxW(NULL, L"usage: wsl2usb-gui.exe [--vmid <wsl-vm-id>] [--emulate] [--no-elevate]",
                        L"wsl2usb", MB_ICONERROR);
            return 2;
        }
    }
    LocalFree(argv);
    if (show_running()) /* before elevating: no UAC prompt for nothing */
        return 0;
    if (elevate && !agent_is_elevated()) {
        if (relaunch_elevated(show) == 0)
            return 0;
        if (GetLastError() != ERROR_CANCELLED) /* not just the user declining UAC */
            MessageBoxW(NULL, L"Could not restart wsl2usb as administrator.", L"wsl2usb", MB_ICONERROR);
        return 1;
    }
    if (agent_init()) {
        MessageBoxW(NULL, L"Winsock failed to start.", L"wsl2usb", MB_ICONERROR);
        return 1;
    }
    InitCommonControlsEx(&icc);

    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"wsl2usb";
    RegisterClassExW(&wc);
    if (!CreateWindowExW(0, L"wsl2usb", L"wsl2usb: USB devices for WSL", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                         CW_USEDEFAULT, 0, 0, NULL, NULL, inst, NULL))
        return 1;
    SetWindowPos(g_wnd, NULL, 0, 0, S(900), S(620), SWP_NOMOVE | SWP_NOZORDER);
    agent_log_hook = log_hook;
    agent_change_hook = change_hook;

    load_rules();
    if (emulate)
        g_emu = agent_enable_emulation();
    apply_rules();
    LOG("wsl2usb-gui built %s %s: offering %d saved device type(s)", __DATE__, __TIME__, g_nrules);
    snprintf(hint, sizeof hint,
             "%s%sTick a device to offer it to WSL: libusb programs there (UHD, ...) use it directly; for a "
             "Linux driver, attach it with sudo wsl2usb attach <bus id>. Untick it to give it back to Windows.",
             vbox_available() ? "" : "VBoxUSB drivers missing: install usbipd-win. ",
             agent_is_elevated() ? "" : "Not running as administrator: Windows will not hand devices over. ");
    set_text(g_hint, hint);
    refresh_list();
    if (!(watch = CreateThread(NULL, 0, watch_thread, NULL, 0, NULL))) {
        MessageBoxW(NULL, L"Could not start looking for WSL.", L"wsl2usb", MB_ICONERROR);
        return 1;
    }
    CloseHandle(watch);

    ShowWindow(g_wnd, show);
    UpdateWindow(g_wnd);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(g_wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return (int)msg.wParam;
}
