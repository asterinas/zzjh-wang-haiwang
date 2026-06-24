# pKVM helper targets --------------------------------------------------------
PKVM_WORK_DIR      ?= .
PKVM_QCOW_IMAGE   ?= $(PKVM_WORK_DIR)/ubuntu.qcow2
PKVM_BZIMAGE_OUT  ?= $(PKVM_WORK_DIR)/bzImage
PKVM_QEMU_BIN     ?= /home/dell/paper/pkvm-ia/qemu/build/qemu-system-x86_64
PKVM_CPU_BASE     ?= 16
PKVM_GDB_PORT     ?= 1234
PKVM_GUEST_GDB_PORT ?= 1235
PKVM_HOST_GDB_PORT ?= $(PKVM_GDB_PORT)
PKVM_SSH_PORT     ?= 2222
PKVM_SUDO         ?= sudo
PKVM_TMUX         ?= tmux
PKVM_TMUX_SESSION ?= pkvm-debug
PKVM_GDB_TMUX_SESSION ?= pkvm-gdb
PKVM_GDB          ?= gdb
PKVM_SSH          ?= ssh
PKVM_QEMU_SNAPSHOT ?= 0
PKVM_MODULES_STAGING := $(PKVM_WORK_DIR)/.modules-staging
PKVM_GDB_HELPER   ?= $(srctree)/vmlinux-gdb.py
PKVM_HOST_VMLINUX ?= $(abspath $(objtree)/vmlinux)
PKVM_GUEST_VMLINUX ?= $(PKVM_WORK_DIR)/vmlinux-guest

PKVM_AFL_CC      ?= $(shell command -v afl-clang-fast 2>/dev/null || command -v afl-gcc 2>/dev/null || echo afl-clang-fast)
PKVM_AFL_FUZZ    ?= afl-fuzz
PKVM_AFL_IN      ?= $(PKVM_WORK_DIR)/fuzz/afl/in
PKVM_AFL_OUT     ?= $(PKVM_WORK_DIR)/fuzz/afl/out
PKVM_AFL_RUNNER  ?= $(PKVM_WORK_DIR)/fuzz/afl/pkvm-afl-runner
PKVM_AFL_TIMEOUT ?= 60000
PKVM_AFL_MEM     ?= none

PHONY += pkvm-bzimage pkvm-modules pkvm pkvm-run pkvm-run-bg pkvm-stop pkvm-gdb
PHONY += pkvm-afl-seeds pkvm-afl-runner pkvm-afl-fuzz pkvm-afl-clean

pkvm-bzimage: bzImage
	@set -eu; \
	WORK_DIR="$(PKVM_WORK_DIR)"; \
	BZ_SRC="$(objtree)/arch/x86/boot/bzImage"; \
	BZ_DEST="$(PKVM_BZIMAGE_OUT)"; \
	mkdir -p "$$WORK_DIR"; \
	install -Dm644 "$$BZ_SRC" "$$BZ_DEST"; \
	echo "Updated $$BZ_DEST"

pkvm-modules: modules
	@set -eu; \
	WORK_DIR="$(PKVM_WORK_DIR)"; \
	QCOW="$(PKVM_QCOW_IMAGE)"; \
	STAGE="$(PKVM_MODULES_STAGING)"; \
	command -v virt-copy-in >/dev/null || { echo >&2 "virt-copy-in not found"; exit 1; }; \
	command -v guestfish >/dev/null || { echo >&2 "guestfish not found"; exit 1; }; \
	[ -f "$$QCOW" ] || { echo >&2 "QCOW image not found: $$QCOW"; exit 1; }; \
	mkdir -p "$$WORK_DIR"; \
	rm -rf "$$STAGE"; \
	mkdir -p "$$STAGE"; \
	KREL=$$(cat include/config/kernel.release); \
	if [ ! -f modules.order ]; then \
		touch modules.order; \
	fi; \
	$(MAKE) INSTALL_MOD_PATH="$$STAGE" modules_install; \
	guestfish --rw -a "$$QCOW" -i rm-rf "/lib/modules/$$KREL" >/dev/null 2>&1 || true; \
	virt-copy-in -a "$$QCOW" "$$STAGE/lib/modules/$$KREL" /lib/modules; \
	rm -rf "$$STAGE"; \
	echo "Refreshed modules in $$QCOW"

pkvm: pkvm-bzimage pkvm-modules
	@set -eu; \
	BZ_DEST="$(PKVM_BZIMAGE_OUT)"; \
	QCOW="$(PKVM_QCOW_IMAGE)"; \
	echo "Updated $$BZ_DEST and refreshed modules in $$QCOW"

pkvm-run:
	@set -eu; \
	command -v $(PKVM_QEMU_BIN) >/dev/null || { echo >&2 "qemu binary not found: $(PKVM_QEMU_BIN)"; exit 1; }; \
	command -v taskset >/dev/null || { echo >&2 "taskset not available"; exit 1; }; \
	[ -f "$(PKVM_BZIMAGE_OUT)" ] || { echo >&2 "Missing bzImage: $(PKVM_BZIMAGE_OUT) (run make pkvm-build)"; exit 1; }; \
	[ -f "$(PKVM_QCOW_IMAGE)" ] || { echo >&2 "Missing qcow image: $(PKVM_QCOW_IMAGE)"; exit 1; }; \
	WORK_DIR="$(PKVM_WORK_DIR)"; \
	PIDFILE="$$WORK_DIR/qemu.pid"; \
	SNAPSHOT_ARG=""; \
	SERIAL_LOG="$$WORK_DIR/serial.log"; \
	MONITOR="$$WORK_DIR/qemu-monitor-socket"; \
	SERIAL_SOCKET="$$WORK_DIR/serial-socket"; \
	mkdir -p "$$WORK_DIR"; \
	if [ "$(PKVM_QEMU_SNAPSHOT)" = "1" ]; then \
		SNAPSHOT_ARG="-snapshot"; \
	fi; \
	$(PKVM_SUDO) rm -f "$$PIDFILE"; \
	$(PKVM_SUDO) rm -f "$$MONITOR"; \
	$(PKVM_SUDO) "$(PKVM_QEMU_BIN)" \
    		$$SNAPSHOT_ARG \
    		-drive file="$(PKVM_QCOW_IMAGE)",format=qcow2 \
    		-machine q35,accel=kvm,kernel-irqchip=on \
    		-cpu host,kvm-pv-unhalt=off,kvm-pv-ipi=off,kvm-pv-sched-yield=off \
    		-device intel-iommu,aw-bits=48 \
    		-m 16G -smp 8 \
    		-name debug-threads=on \
    		-vga none \
    		-display none \
    		-device virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56 \
    		-netdev user,id=net0,hostfwd=tcp::$(PKVM_SSH_PORT)-:22,hostfwd=tcp:127.0.0.1:1235-:1234 \
    		-serial stdio \
    		-monitor unix:"$$MONITOR",server,nowait \
    		-pidfile "$$PIDFILE" \
    		-gdb tcp:127.0.0.1:$(PKVM_GDB_PORT) \
    		-kernel "$(PKVM_BZIMAGE_OUT)" \
    		-virtfs local,path=./,mount_tag=host_share,security_model=passthrough,id=host_share \
    		-append "root=/dev/sda2 console=ttyS0,115200n8 earlyprintk=ttyS0,115200n8 loglevel=8 ignore_loglevel printk.devkmsg=on kvm-intel.pkvm=1 nokaslr systemd.mask=NetworkManager-wait-online.service systemd.mask=systemd-networkd-wait-online.service"

pkvm-run-bg:
	@set -eu; \
	command -v nohup >/dev/null || { echo >&2 "nohup not available"; exit 1; }; \
	WORK_DIR="$(PKVM_WORK_DIR)"; \
	LOG_DIR="$$WORK_DIR/fuzz/out"; \
	LOG_FILE="$$LOG_DIR/host-$$(date +%Y%m%d-%H%M%S).log"; \
	mkdir -p "$$LOG_DIR"; \
	nohup $(MAKE) pkvm-run >"$$LOG_FILE" 2>&1 & \
	echo $$! > "$$WORK_DIR/qemu-wrapper.pid"; \
	echo "Started pkvm host in background, log=$$LOG_FILE pid=$$(cat "$$WORK_DIR/qemu-wrapper.pid")"

pkvm-stop:
	@set -eu; \
	WORK_DIR="$(PKVM_WORK_DIR)"; \
	WRAPPER_PIDFILE="$$WORK_DIR/qemu-wrapper.pid"; \
	QEMU_PIDFILE="$$WORK_DIR/qemu.pid"; \
	QEMU_PID=""; \
	WRAPPER_PID=""; \
	if $(PKVM_SUDO) test -f "$$QEMU_PIDFILE"; then \
		QEMU_PID="$$( $(PKVM_SUDO) cat "$$QEMU_PIDFILE" 2>/dev/null || true )"; \
		if [ -n "$$QEMU_PID" ]; then \
			$(PKVM_SUDO) kill "$$QEMU_PID" || true; \
		fi; \
		$(PKVM_SUDO) rm -f "$$QEMU_PIDFILE"; \
	fi; \
	$(PKVM_SUDO) pkill -f "$(notdir $(PKVM_QEMU_BIN)).*$(notdir $(PKVM_QCOW_IMAGE))" >/dev/null 2>&1 || true; \
	if [ -f "$$WRAPPER_PIDFILE" ]; then \
		WRAPPER_PID="$$(cat "$$WRAPPER_PIDFILE" 2>/dev/null || true)"; \
		if [ -n "$$WRAPPER_PID" ]; then \
			kill "$$WRAPPER_PID" || true; \
		fi; \
		rm -f "$$WRAPPER_PIDFILE"; \
	fi; \
	rm -f "$$WORK_DIR/qemu-monitor-socket"; \
	echo "Stopped pkvm host processes"


pkvm-gdb:
	@set -eu; \
	command -v $(PKVM_TMUX) >/dev/null || { echo >&2 "tmux not found"; exit 1; }; \
	command -v $(PKVM_GDB) >/dev/null || { echo >&2 "gdb not found"; exit 1; }; \
	[ -f "$(PKVM_GDB_HELPER)" ] || { echo >&2 "Missing gdb helper: $(PKVM_GDB_HELPER)"; exit 1; }; \
	[ -f "$(PKVM_HOST_VMLINUX)" ] || { echo >&2 "Missing host vmlinux: $(PKVM_HOST_VMLINUX)"; exit 1; }; \
	[ -f "$(PKVM_GUEST_VMLINUX)" ] || { echo >&2 "Missing guest vmlinux: $(PKVM_GUEST_VMLINUX)"; exit 1; }; \
	TMUX_SESSION="$(PKVM_GDB_TMUX_SESSION)"; \
	if $(PKVM_TMUX) has-session -t "$$TMUX_SESSION" 2>/dev/null; then \
		$(PKVM_TMUX) kill-session -t "$$TMUX_SESSION"; \
	fi; \
	HOST_CMD="cd '$(CURDIR)' && $(PKVM_GDB) -ex \"add-auto-load-safe-path $(dir $(PKVM_GDB_HELPER))\" -ex \"target remote :$(PKVM_HOST_GDB_PORT)\" -ex \"source $(PKVM_GDB_HELPER)\" -ex \" set non-stop on\" -ex \" set mi-async on\" \"$(PKVM_HOST_VMLINUX)\""; \
	GUEST_CMD="cd '$(PKVM_WORK_DIR)' && $(PKVM_GDB) -ex \"target remote :$(PKVM_GUEST_GDB_PORT)\" \"$(PKVM_GUEST_VMLINUX)\""; \
	$(PKVM_TMUX) new-session -d -s "$$TMUX_SESSION" "$$HOST_CMD"; \
	$(PKVM_TMUX) split-window -h -t "$$TMUX_SESSION" "$$GUEST_CMD"; \
	$(PKVM_TMUX) select-pane -L -t "$$TMUX_SESSION"; \
	$(PKVM_TMUX) attach -t "$$TMUX_SESSION"

pkvm-afl-seeds:
	@set -eu; \
	python3 "$(PKVM_WORK_DIR)/fuzz/make_corpus.py" >/dev/null; \
	mkdir -p "$(PKVM_AFL_IN)"; \
	cp -f "$(PKVM_WORK_DIR)"/fuzz/corpus/*.case "$(PKVM_AFL_IN)"/; \
	echo "Prepared AFL seeds in $(PKVM_AFL_IN)"

pkvm-afl-runner:
	@set -eu; \
	command -v $(PKVM_AFL_CC) >/dev/null || { echo >&2 "AFL++ compiler not found: $(PKVM_AFL_CC)"; exit 1; }; \
	mkdir -p "$(dir $(PKVM_AFL_RUNNER))"; \
	$(PKVM_AFL_CC) -O2 -Wall -Wextra -o "$(PKVM_AFL_RUNNER)" "$(PKVM_WORK_DIR)/fuzz/afl_pkvm_runner.c"; \
	chmod +x "$(PKVM_WORK_DIR)/fuzz/afl_run_one.sh"; \
	echo "Built $(PKVM_AFL_RUNNER)"

pkvm-afl-fuzz: pkvm-afl-seeds pkvm-afl-runner
	@set -eu; \
	command -v $(PKVM_AFL_FUZZ) >/dev/null || { echo >&2 "AFL++ fuzzer not found: $(PKVM_AFL_FUZZ)"; exit 1; }; \
	mkdir -p "$(PKVM_AFL_OUT)" "$(PKVM_WORK_DIR)/fuzz/afl/tmp" "$(PKVM_WORK_DIR)/fuzz/afl/remote-out" "$(PKVM_WORK_DIR)/fuzz/afl/work"; \
	PKVM_AFL_ROOT="$(abspath $(PKVM_WORK_DIR))" \
	$(PKVM_AFL_FUZZ) -i "$(PKVM_AFL_IN)" -o "$(PKVM_AFL_OUT)" -m "$(PKVM_AFL_MEM)" -t "$(PKVM_AFL_TIMEOUT)" -x "$(PKVM_WORK_DIR)/fuzz/afl.dict" -- "$(PKVM_AFL_RUNNER)" @@

pkvm-afl-clean:
	@set -eu; \
	rm -rf "$(PKVM_WORK_DIR)/fuzz/afl"
