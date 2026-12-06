/*
 * wsl2usb-agent: console front end of the Windows agent (agent.c).
 *
 *   wsl2usb-agent.exe --vmid <wsl-vm-id> [--port 3240] [--emulate]
 *                     [--allow VID:PID]... [--allow-busid BUS-PORT]... [--idle-exit SECONDS]
 *
 * The WSL VM ID changes on every WSL restart; the WSL side passes the current
 * one (`wslinfo --vm-id`). wsl2usb-gui.exe finds it by itself.
 */
#include "agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static DWORD WINAPI idle_watch(LPVOID p)
{
    DWORD limit = (DWORD)(uintptr_t)p * 1000;
    for (;;) {
        Sleep(1000);
        if (agent_idle_ms() > limit) {
            LOG("idle for %lu s, exiting", (unsigned long)(limit / 1000));
            ExitProcess(0);
        }
    }
}

static void usage(void)
{
    fprintf(stderr,
            "usage: wsl2usb-agent.exe --vmid <wsl-vm-id> [--port N] [--emulate]\n"
            "                         [--allow VID:PID|VID:*]... [--allow-busid BUS-PORT]... [--allow-all]\n"
            "                         [--idle-exit SECONDS]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    static agent_allowlist_t allow;
    const char *vmid = NULL;
    unsigned port = WSL2USB_VSOCK_PORT, idle_exit = 0;
    int emulate = 0, real;
    SOCKET ls;

    if (agent_init())
        return 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--vmid") && i + 1 < argc) {
            vmid = argv[++i];
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            port = (unsigned)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--idle-exit") && i + 1 < argc) {
            idle_exit = (unsigned)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--emulate")) {
            emulate = 1;
        } else if (!strcmp(argv[i], "--allow-all")) {
            allow.all = 1;
        } else if (!strcmp(argv[i], "--allow") && i + 1 < argc && allow.nids < AGENT_MAX_ALLOW) {
            if (agent_parse_id(argv[++i], &allow.ids[allow.nids].vid, &allow.ids[allow.nids].pid))
                usage();
            allow.nids++;
        } else if (!strcmp(argv[i], "--allow-busid") && i + 1 < argc && allow.nbusids < AGENT_MAX_ALLOW) {
            snprintf(allow.busids[allow.nbusids++], sizeof allow.busids[0], "%s", argv[++i]);
        } else {
            usage();
        }
    }
    if (!vmid)
        usage();
    real = allow.all || allow.nids || allow.nbusids;
    if (emulate) {
        agent_enable_emulation();
        if (allow.nbusids < AGENT_MAX_ALLOW) /* the console agent always offers it */
            snprintf(allow.busids[allow.nbusids++], sizeof allow.busids[0], "emu-1");
    }
    agent_set_allowlist(&allow);

    ls = agent_listen(vmid, port);
    if (ls == INVALID_SOCKET)
        return 1;
    LOG("wsl2usb-agent built %s %s, listening on vsock port %u for VM %s", __DATE__, __TIME__, port, vmid);
    if (real) {
        LOG("real devices: %s, VBoxUSB drivers %s, %s", allow.all ? "all allowed" : "allowlist",
            vbox_available() ? "present" : "MISSING (install usbipd-win)",
            agent_is_elevated() ? "elevated" : "NOT elevated (capture needs administrator)");
    }
    if (idle_exit)
        CloseHandle(CreateThread(NULL, 0, idle_watch, (LPVOID)(uintptr_t)idle_exit, 0, NULL));
    LOG("accept failed: %d", agent_serve(ls));
    return 1;
}
