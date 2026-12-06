# Transport benchmark: WSL2 <-> Windows over TCP (mirrored 127.0.0.1) vs Hyper-V socket,
# and shared memory through WSLg's section-backed virtio-fs share (`make shm`).
# `make run` starts the Windows side through interop, then runs both clients.

CC    ?= gcc
MINGW ?= x86_64-w64-mingw32-gcc
# Must be outside WSL's ephemeral range (/proc/sys/net/ipv4/ip_local_port_range),
# which mirrored mode reserves on the Windows side.
PORT  ?= 38517
# where `make shm` mounts WSLg's shared-memory share (needs GUI apps enabled, sudo once per boot)
SHM_DIR ?= /mnt/wsl2usb-shm

all: hvbench.exe hvbench-client shmbench.exe shmbench-client

hvbench.exe: hvbench_win.c
	$(MINGW) -O2 -Wall -static -o $@ $< -lws2_32

hvbench-client: hvbench_linux.c
	$(CC) -O2 -Wall -pthread -o $@ $<

# request/response suite (USB/IP-shaped messages)
run: all
	./hvbench.exe $$(wslinfo --vm-id -n) $(PORT) 60 & \
	HVB_BUF=131072 ./hvbench-client vsock $(PORT); \
	./hvbench-client tcp 127.0.0.1 $(PORT) --quit; \
	wait

shmbench.exe: shmbench_win.c shmbench.h
	$(MINGW) -O2 -Wall -Wextra -static -municode -o $@ shmbench_win.c

shmbench-client: shmbench_linux.c shmbench.h
	$(CC) -O2 -Wall -Wextra -pthread -o $@ shmbench_linux.c

# shared-memory round trips and ring throughput (spin-polled on both sides)
shm: shmbench.exe shmbench-client
	mountpoint -q $(SHM_DIR) || { sudo mkdir -p $(SHM_DIR) && sudo mount -t virtiofs wslg $(SHM_DIR) -o dax=always; }
	./shmbench-client $(SHM_DIR)/shmbench & \
	./shmbench.exe 'Local\WSL\'"$$(wslinfo --vm-id -n)"'\wslg\shmbench'; \
	wait

# full-duplex streaming suite (USRP B210-shaped)
stream: all
	./hvbench.exe $$(wslinfo --vm-id -n) $(PORT) 60 & \
	HVB_BUF=131072 ./hvbench-client vsock $(PORT) --stream; \
	./hvbench-client tcp 127.0.0.1 $(PORT) --stream --quit; \
	wait

clean:
	rm -f hvbench.exe hvbench-client shmbench.exe shmbench-client

.PHONY: all run stream shm clean
