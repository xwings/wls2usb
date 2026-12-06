/*
 * guictl: drive a running wsl2usb-gui.exe from scripts, the way a user would
 * (test tool; see gui-smoke.sh). Must run at the GUI's integrity level: an
 * elevated GUI needs an elevated guictl.
 *
 *   guictl rows                       one line per device: [x] busid | VID:PID | name | speed | state
 *   guictl tick <busid> on|off        click the device's checkbox
 *   guictl wait <busid> <state> [s]   wait until the State column reads <state> (default 15 s)
 *   guictl status                     the status and hint lines
 *   guictl dialog                     text and buttons of an open message box
 *   guictl answer <button>            press a message box button, e.g. OK
 *   guictl close                      close the window (as the title bar's X does)
 */
#include <windows.h>
#include <commctrl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static HWND g_main, g_list;
static HANDLE g_proc;
static DWORD g_pid;

static int attach(void)
{
    g_main = FindWindowW(L"wsl2usb", NULL);
    if (!g_main) {
        fprintf(stderr, "guictl: no wsl2usb-gui window\n");
        return -1;
    }
    g_list = FindWindowExW(g_main, NULL, WC_LISTVIEWW, NULL);
    GetWindowThreadProcessId(g_main, &g_pid);
    g_proc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, g_pid);
    if (!g_list || !g_proc) {
        fprintf(stderr, "guictl: cannot open the GUI process (error %lu)\n", GetLastError());
        return -1;
    }
    return 0;
}

/* Send a ListView message whose lParam is an LVITEMW (plus text buffer) in the GUI's memory. */
static LRESULT lv_call(UINT msg, WPARAM wp, LVITEMW *it, WCHAR *text, int cch)
{
    char *remote = VirtualAllocEx(g_proc, NULL, sizeof *it + (size_t)cch * sizeof(WCHAR), MEM_COMMIT, PAGE_READWRITE);
    LVITEMW copy = *it;
    LRESULT r;

    if (!remote)
        return -1;
    if (text)
        copy.pszText = (WCHAR *)(remote + sizeof copy), copy.cchTextMax = cch;
    WriteProcessMemory(g_proc, remote, &copy, sizeof copy, NULL);
    r = SendMessageW(g_list, msg, wp, (LPARAM)remote);
    if (text)
        ReadProcessMemory(g_proc, remote + sizeof copy, text, (size_t)cch * sizeof(WCHAR), NULL);
    VirtualFreeEx(g_proc, remote, 0, MEM_RELEASE);
    return r;
}

static void cell(int row, int col, char *out, int cap)
{
    WCHAR w[256] = L"";
    LVITEMW it;

    memset(&it, 0, sizeof it);
    it.iSubItem = col;
    lv_call(LVM_GETITEMTEXTW, (WPARAM)row, &it, w, 256);
    w[255] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL))
        out[0] = 0;
}

static int rows(void)
{
    int n = (int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0);
    for (int i = 0; i < n; i++) {
        char c[5][256];
        int checked = ((UINT)SendMessageW(g_list, LVM_GETITEMSTATE, (WPARAM)i, LVIS_STATEIMAGEMASK) >> 12) == 2;
        for (int k = 0; k < 5; k++)
            cell(i, k, c[k], sizeof c[k]);
        printf("[%c] %s | %s | %s | %s | %s\n", checked ? 'x' : ' ', c[0], c[1], c[2], c[3], c[4]);
    }
    return 0;
}

static int find_row(const char *busid)
{
    int n = (int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0);
    for (int i = 0; i < n; i++) {
        char b[256];
        cell(i, 0, b, sizeof b);
        if (!strcmp(b, busid))
            return i;
    }
    return -1;
}

static int tick(const char *busid, int on)
{
    int row = find_row(busid);
    LVITEMW it;

    if (row < 0) {
        fprintf(stderr, "guictl: no row %s\n", busid);
        return 1;
    }
    memset(&it, 0, sizeof it);
    it.stateMask = LVIS_STATEIMAGEMASK;
    it.state = INDEXTOSTATEIMAGEMASK(on ? 2 : 1);
    return lv_call(LVM_SETITEMSTATE, (WPARAM)row, &it, NULL, 0) ? 0 : 1;
}

static int wait_state(const char *busid, const char *state, int seconds)
{
    char now[256] = "";
    for (int t = 0; t <= seconds * 10; t++) {
        int row = find_row(busid);
        if (row >= 0) {
            cell(row, 4, now, sizeof now);
            if (!strcmp(now, state))
                return 0;
        }
        Sleep(100);
    }
    fprintf(stderr, "guictl: %s is '%s', not '%s'\n", busid, now, state);
    return 1;
}

static BOOL CALLBACK print_static(HWND w, LPARAM lp)
{
    WCHAR cls[32], text[1024];
    char u[3072];

    (void)lp;
    GetClassNameW(w, cls, 32);
    if (!_wcsicmp(cls, L"Static") && GetWindowTextW(w, text, 1024) &&
        WideCharToMultiByte(CP_UTF8, 0, text, -1, u, sizeof u, NULL, NULL))
        printf("%s\n", u);
    return TRUE;
}

/* The GUI process's message box, if one is open. */
static HWND find_dialog(void)
{
    HWND w = NULL;
    while ((w = FindWindowExW(NULL, w, L"#32770", NULL))) {
        DWORD pid;
        GetWindowThreadProcessId(w, &pid);
        if (pid == g_pid && IsWindowVisible(w))
            return w;
    }
    return NULL;
}

static BOOL CALLBACK print_control(HWND w, LPARAM lp)
{
    WCHAR cls[32], text[1024];
    char u[3072];

    (void)lp;
    GetClassNameW(w, cls, 32);
    if (GetWindowTextW(w, text, 1024) && WideCharToMultiByte(CP_UTF8, 0, text, -1, u, sizeof u, NULL, NULL))
        printf("%ls: %s\n", cls, u);
    return TRUE;
}

static int answer(const char *button)
{
    HWND d = find_dialog(), b = NULL;
    WCHAR want[64];

    if (!d) {
        fprintf(stderr, "guictl: no dialog\n");
        return 1;
    }
    MultiByteToWideChar(CP_UTF8, 0, button, -1, want, 64);
    while ((b = FindWindowExW(d, b, L"Button", NULL))) {
        WCHAR text[64];
        GetWindowTextW(b, text, 64);
        if (!_wcsicmp(text, want) || (text[0] == L'&' && !_wcsicmp(text + 1, want))) {
            SendMessageW(b, BM_CLICK, 0, 0);
            return 0;
        }
    }
    fprintf(stderr, "guictl: no button %s\n", button);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2 || attach())
        return 2;
    if (!strcmp(argv[1], "rows"))
        return rows();
    if (!strcmp(argv[1], "tick") && argc == 4)
        return tick(argv[2], !strcmp(argv[3], "on"));
    if (!strcmp(argv[1], "wait") && argc >= 4)
        return wait_state(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 15);
    if (!strcmp(argv[1], "status"))
        return !EnumChildWindows(g_main, print_static, 0);
    if (!strcmp(argv[1], "dialog")) {
        HWND d = find_dialog();
        return d ? !EnumChildWindows(d, print_control, 0) : 1;
    }
    if (!strcmp(argv[1], "answer") && argc == 3)
        return answer(argv[2]);
    if (!strcmp(argv[1], "close"))
        return !PostMessageW(g_main, WM_CLOSE, 0, 0);
    fprintf(stderr, "usage: guictl rows | tick <busid> on|off | wait <busid> <state> [s] | status | dialog |"
                    " answer <button> | close\n");
    return 2;
}
