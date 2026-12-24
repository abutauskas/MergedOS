# SPDX-License-Identifier: BSD-2-Clause
#
# MergedOS build system
#
#   make              build the kernel            (build/mergedos.elf, .elf32)
#   make run          boot it in QEMU             (VGA window + serial on stdio)
#   make run-serial   boot it headless            (serial console only)
#   make test         host unit tests + QEMU boot self-test
#   make iso          GRUB-bootable ISO image     (needs grub-mkrescue, xorriso)
#   make tools        host tools                  (build/host/mpkg)
#   make clean
#
# Useful variables:
#   CROSS=x86_64-elf-   cross toolchain prefix (not needed on x86-64 Linux)
#   QEMU_MEM=64         guest RAM in MiB for run / test-boot
#   APPEND="de=tiling"  kernel command line for run targets

.DEFAULT_GOAL := all

BUILD    ?= build
CROSS    ?=
CC       := $(CROSS)gcc
LD       := $(CROSS)ld
OBJCOPY  := $(CROSS)objcopy
HOSTCC   ?= cc
PYTHON   ?= python3
QEMU     ?= qemu-system-x86_64
QEMU_MEM ?= 64
APPEND   ?=
VERSION  := 0.1.0

KERNEL_ELF   := $(BUILD)/mergedos.elf
KERNEL_ELF32 := $(BUILD)/mergedos.elf32
INITRD       := $(BUILD)/initrd.tar
NTRT_BIN     := $(BUILD)/ntrt/ntrt.bin
ISO          := $(BUILD)/mergedos.iso

# ---- sources -----------------------------------------------------------------

# Portable code: linked into the kernel *and* into host tests/tools.
SHARED_C := \
	abi_dispatch/binfmt.c \
	abi_dispatch/dispatch.c \
	abi_dispatch/errno_map.c \
	abi_dispatch/identity.c \
	abi_dispatch/personality_linux.c \
	abi_dispatch/personality_freebsd.c \
	abi_dispatch/personality_xnu.c \
	abi_dispatch/personality_nt.c \
	kernel/ramfs.c \
	kernel/net/netcore.c \
	kernel/net/tcp.c \
	hardware_probe/hw_classify.c \
	de_selector/de_policy.c \
	pkg_translate/tar.c \
	pkg_translate/inflate.c \
	pkg_translate/xz.c \
	pkg_translate/zstd.c \
	pkg_translate/squashfs.c \
	pkg_translate/bundles.c \
	pkg_translate/containers.c \
	pkg_translate/pkgfmt.c \
	pkg_translate/metadata.c \
	pkg_translate/appbundle.c \
	pkg_translate/depmap.c \
	pkg_translate/translate.c \
	pkg_translate/merged.c \
	installer/sha256.c \
	installer/drbg.c \
	mergedfence/fence.c \
	src/msh/cmdmap.c \
	src/msh/pathmap.c \
	filetype/identify.c \
	filetype/view.c \
	filetype/image.c \
	browser/html.c \
	browser/layout.c \
	browser/http.c \
	browser/fetch.c \
	browser/browser.c

# Portable UI toolkit, disk layout code and setup wizard: kernel and unit tests.
UI_C := \
	desktop/desktop.c \
	ui/widgets.c \
	ui/aa.c \
	kernel/font5x7.c \
	ui/text.c \
	storage/disk.c \
	installer/config.c \
	installer/login.c \
	installer/wizard.c \
	installer/i18n.c \
	installer/selfcheck.c

# Kernel-only code.
KERNEL_C := \
	kernel/setup.c \
	kernel/deskrun.c \
	kernel/deskweb.c \
	kernel/entropy.c \
	kernel/rtc.c \
	kernel/ata.c \
	kernel/ahci.c \
	kernel/net/netdev.c \
	kernel/net/sockets.c \
	kernel/net/virtio_net.c \
	kernel/net/e1000.c \
	kernel/kmain.c \
	kernel/console.c \
	kernel/printk.c \
	kernel/string.c \
	kernel/bootinfo.c \
	kernel/pmm.c \
	kernel/vmm.c \
	kernel/time.c \
	kernel/gfx.c \
	kernel/mouse.c \
	kernel/task.c \
	kernel/proc.c \
	kernel/vfs.c \
	kernel/kmalloc.c \
	kernel/ntload.c \
	kernel/sched.c \
	kernel/syscall.c \
	kernel/umm.c \
	kernel/lxsys.c \
	kernel/lxpoll.c \
	kernel/socket.c \
	kernel/unix.c \
	kernel/winetest.c \
	kernel/ia32.c \
	kernel/initrd.c \
	kernel/monitor.c \
	kernel/arch/x86_64/cpu.c \
	kernel/arch/x86_64/traps.c \
	hardware_probe/hwprobe.c \
	hardware_probe/cpuid.c \
	hardware_probe/pci.c \
	hardware_probe/acpi.c \
	de_selector/de_menu.c \
	de_selector/de_session.c

KERNEL_S := \
	kernel/arch/x86_64/boot.S \
	kernel/arch/x86_64/entry.S \
	kernel/initrd_blob.S

TEST_C := tests/test_main.c tests/test_abi.c tests/test_pe.c tests/test_de_msh.c tests/test_pkg.c tests/test_codec.c tests/test_ui.c tests/test_storage.c tests/test_desktop.c tests/test_fence.c tests/test_filetype.c tests/test_ramfs.c tests/test_darwin.c tests/test_net.c tests/test_browser.c \
	tests/test_wayland.c src/wayland/wl_wire.c src/wayland/wl_comp.c src/wayland/wl_keymap.c

KOBJS := $(patsubst %,$(BUILD)/obj/%.o,$(basename $(KERNEL_S) $(KERNEL_C) $(SHARED_C) $(UI_C)))
KDEPS := $(KOBJS:.o=.d)

# ---- flags -------------------------------------------------------------------

INCLUDES := -Ikernel/include -I.
WARNINGS := -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes -Wshadow

# -Os + no SSE/x87 in the kernel: small image, and no FPU state to save on
# kernel entry. -mno-red-zone because exceptions arrive on the current stack.
KCFLAGS := -std=gnu11 -Os -g $(WARNINGS) \
	-ffreestanding -fno-stack-protector -fno-pic -fno-pie -fcf-protection=none \
	-mno-red-zone -mcmodel=kernel -mgeneral-regs-only \
	-fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns \
	-DMERGEDOS_VERSION=\"$(VERSION)\" $(INCLUDES)
KASFLAGS := $(INCLUDES) -DINITRD_FILE=\"$(INITRD)\"
KLDFLAGS := -n -nostdlib -z max-page-size=0x1000 -z noexecstack \
	-T kernel/arch/x86_64/linker.ld \
	$(shell $(LD) --help 2>/dev/null | grep -q no-warn-rwx-segments && echo --no-warn-rwx-segments)

HOST_CFLAGS := -std=gnu11 -O1 -g $(WARNINGS) -DMERGEDOS_HOSTED \
	-DMERGEDOS_VERSION=\"$(VERSION)\" $(INCLUDES)
HOST_SAN ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined

# ---- kernel ------------------------------------------------------------------

.PHONY: all
all: $(KERNEL_ELF32)

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/obj/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(KASFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/obj/kernel/initrd_blob.o: $(INITRD)

# ---- built-in Win32 runtime ---------------------------------------------------
#
# User-mode code (Microsoft x64 calling convention) linked at a fixed address
# and embedded in the kernel as a flat binary; see src/ntrt/ntrt_abi.h.

NTRT_SRC  := src/ntrt/start.S src/ntrt/kernel32.c src/ntrt/crt.c src/ntrt/ldr.c src/ntrt/ntdll.c src/ntrt/rtl.c src/ntrt/ntsync.c src/ntrt/ntreg.c src/ntrt/ntexc.c src/ntrt/user.c
NTRT_OBJS := $(patsubst src/ntrt/%,$(BUILD)/ntrt/%.o,$(basename $(NTRT_SRC)))
NTRT_CFLAGS := -std=gnu11 -Os $(WARNINGS) -ffreestanding -fno-builtin -fshort-wchar \
	-fno-stack-protector -fno-pic -fno-pie -fcf-protection=none -mcmodel=small \
	-fno-asynchronous-unwind-tables -fno-tree-loop-distribute-patterns -I.

$(BUILD)/ntrt/%.o: src/ntrt/%.c src/ntrt/rt.h src/ntrt/nt.h src/ntrt/ntrt_abi.h
	@mkdir -p $(dir $@)
	$(CC) $(NTRT_CFLAGS) -c $< -o $@

$(BUILD)/ntrt/%.o: src/ntrt/%.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

$(NTRT_BIN): $(NTRT_OBJS) src/ntrt/ntrt.ld
	$(LD) -nostdlib -static -z noexecstack -T src/ntrt/ntrt.ld -o $(BUILD)/ntrt/ntrt.elf $(NTRT_OBJS)
	$(OBJCOPY) -O binary $(BUILD)/ntrt/ntrt.elf $@

$(KERNEL_ELF): $(KOBJS) kernel/arch/x86_64/linker.ld
	$(LD) $(KLDFLAGS) -o $@ $(KOBJS)

# QEMU's -kernel Multiboot loader only accepts 32-bit ELF containers. The code
# inside is unchanged; GRUB can boot either file.
$(KERNEL_ELF32): $(KERNEL_ELF)
	$(OBJCOPY) -O elf32-i386 $< $@
	@size=$$(stat -c %s $@ 2>/dev/null || stat -f %z $@); \
	 echo "built $@ ($$((size / 1024)) KiB on disk)"

# ---- guest programs and boot ramdisk -----------------------------------------
#
# Each guest is one assembly file that spells out its own executable headers
# (ELF, PE32+, Mach-O), so "assemble + objcopy -O binary" yields the final file.

GUEST_BINS := $(addprefix $(BUILD)/guest/,hello.linux hello.freebsd hello.macho hello.exe spin.linux)

define GUEST_RULE
$(BUILD)/guest/$(1): src/guest/$(2)
	@mkdir -p $$(dir $$@)
	$(CC) -c $$< -o $$@.o
	$(OBJCOPY) -O binary -j .text $$@.o $$@
	@chmod +x $$@
endef
# Processes, threads, signals, ramfs: freestanding C on raw Linux system calls,
# linked by the host toolchain into an ordinary static ELF executable.
$(BUILD)/guest/proctest.linux: src/guest/proctest.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -static -nostdlib -ffreestanding -fno-pic -no-pie \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -s -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ $<
GUEST_BINS += $(BUILD)/guest/proctest.linux

$(BUILD)/guest/nettest.linux: src/guest/nettest.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -static -nostdlib -ffreestanding -fno-pic -no-pie \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -s -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ $<
GUEST_BINS += $(BUILD)/guest/nettest.linux

# /dev/mwm end to end (driven by tools/e2e-test.py with the emulated mouse and keyboard).
$(BUILD)/guest/mwmtest.linux: src/guest/mwmtest.c kernel/include/mergedos/mwm.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -static -nostdlib -ffreestanding -fno-pic -no-pie -I. \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -s -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ $<
GUEST_BINS += $(BUILD)/guest/mwmtest.linux

# The Wayland compositor (docs/WAYLAND.md): a static Linux ELF on raw system calls.
WL_SRC := src/wayland/wl_main.c src/wayland/wl_wire.c src/wayland/wl_comp.c src/wayland/wl_keymap.c
$(BUILD)/guest/wl_comp.linux: $(WL_SRC) src/wayland/wl.h kernel/include/mergedos/mwm.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -Wall -Wextra -static -nostdlib -ffreestanding -fno-pic -no-pie -I. \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -fno-tree-loop-distribute-patterns -s -Wl,--build-id=none \
		-Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ $(WL_SRC)
GUEST_BINS += $(BUILD)/guest/wl_comp.linux

# In-guest Wayland client (starts wl_comp, shows a window, waits for input); see tools/e2e-test.py.
$(BUILD)/guest/wlclient.linux: src/guest/wlclient.c src/wayland/wl_wire.c src/wayland/wl.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -Wall -Wextra -static -nostdlib -ffreestanding -fno-pic -no-pie -I. \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -fno-tree-loop-distribute-patterns -s -Wl,--build-id=none \
		-Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ src/guest/wlclient.c src/wayland/wl_wire.c
GUEST_BINS += $(BUILD)/guest/wlclient.linux

# Starts the compositor and Wine for the shell's `wine` command (kernel/monitor.c).
$(BUILD)/guest/winegui.linux: src/guest/winegui.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -Os -Wall -Wextra -static -nostdlib -ffreestanding -fno-pic -no-pie \
		-fno-stack-protector -fcf-protection=none -fno-asynchronous-unwind-tables \
		-fno-builtin -fno-tree-loop-distribute-patterns -s -Wl,--build-id=none \
		-Wl,-z,noexecstack -Wl,-z,noseparate-code -o $@ $<
# (copied into the boot module, not the kernel initrd: see USER_TAR)

$(eval $(call GUEST_RULE,hello.linux,hello_linux.S))
$(eval $(call GUEST_RULE,hello.freebsd,hello_freebsd.S))
$(eval $(call GUEST_RULE,hello.macho,hello_macho.S))
$(eval $(call GUEST_RULE,hello.exe,hello_pe.S))
$(eval $(call GUEST_RULE,spin.linux,spin_linux.S))

# A real C program against the unmodified musl libc, when musl-gcc is installed.
# Without it an empty file is produced and the kernel reports the check as skipped.
MUSL_CC ?= musl-gcc
$(BUILD)/guest/demo.musl: src/guest/musl_demo.c
	@mkdir -p $(dir $@)
	@if command -v $(MUSL_CC) >/dev/null 2>&1; then \
		$(MUSL_CC) -static -no-pie -O2 -s -o $@ $<; \
	else echo "note: $(MUSL_CC) not found, bin/demo.musl left out"; : > $@; fi
GUEST_BINS += $(BUILD)/guest/demo.musl

# Dynamically linked test programs: run natively under their own, unmodified
# dynamic linkers (glibc ld-linux, musl ld-musl). Built when the toolchain is
# present; otherwise empty files, and the kernel reports the checks as skipped.
# They live only in the sysroot module (build/sysroot.tar), not the ramdisk.
GNU_CC ?= gcc
$(BUILD)/guest/libdyntest.so: src/guest/libdyntest.c
	@mkdir -p $(dir $@)
	@if command -v $(GNU_CC) >/dev/null 2>&1; then \
		$(GNU_CC) -O2 -fPIC -shared -s -o $@ $<; \
	else : > $@; fi
$(BUILD)/guest/dyntest.gnu: src/guest/dyntest.c $(BUILD)/guest/libdyntest.so
	@mkdir -p $(dir $@)
	@if command -v $(GNU_CC) >/dev/null 2>&1; then \
		$(GNU_CC) -O2 -s -DLIBC_NAME='"glibc"' -DDLLIB='"/lib/libdyntest.so"' \
			-o $@ $< -ldl; \
	else echo "note: $(GNU_CC) not found, dyntest.gnu left out"; : > $@; fi
$(BUILD)/guest/libdyntest-musl.so: src/guest/libdyntest.c
	@mkdir -p $(dir $@)
	@if command -v $(MUSL_CC) >/dev/null 2>&1; then \
		$(MUSL_CC) -O2 -fPIC -shared -s -o $@ $<; \
	else : > $@; fi
$(BUILD)/guest/dyntest.musl: src/guest/dyntest.c $(BUILD)/guest/libdyntest-musl.so
	@mkdir -p $(dir $@)
	@if command -v $(MUSL_CC) >/dev/null 2>&1; then \
		$(MUSL_CC) -O2 -s -DLIBC_NAME='"musl"' -DDLLIB='"/lib/libdyntest-musl.so"' \
			-o $@ $<; \
	else echo "note: $(MUSL_CC) not found, dyntest.musl left out"; : > $@; fi
$(BUILD)/guest/lxtest.linux: src/guest/lxtest.c
	@mkdir -p $(dir $@)
	@if command -v $(MUSL_CC) >/dev/null 2>&1; then \
		$(MUSL_CC) -static -no-pie -O1 -s -o $@ $<; \
	else echo "note: $(MUSL_CC) not found, lxtest left out"; : > $@; fi
DYN_BINS := $(BUILD)/guest/lxtest.linux $(BUILD)/guest/dyntest.gnu $(BUILD)/guest/libdyntest.so \
	    $(BUILD)/guest/dyntest.musl $(BUILD)/guest/libdyntest-musl.so
GUEST_BINS += $(DYN_BINS)

# Darwin user space: MergedOS's own dyld and libSystem.B.dylib plus small
# command-line programs, built as x86-64 Mach-O with the host clang and
# ld64.lld (apt: clang lld). Without them empty files are produced and the
# kernel reports the checks as skipped. Installed only in the sysroot module,
# laid out as a Darwin root: usr/lib/{dyld,libSystem.B.dylib,...}.
DARWIN_CC ?= clang
DARWIN_LLD ?= $(shell for c in ld64.lld ld64.lld-18; do command -v $$c && break; done 2>/dev/null)
DARWIN_DIR := $(BUILD)/guest/darwin
DARWIN_ROOT := $(DARWIN_DIR)/root
DARWIN_LINKROOT := $(DARWIN_DIR)/linkroot
DARWIN_CFLAGS := -target x86_64-apple-macos10.15 -ffreestanding -fPIC -Os -fno-stack-protector \
	-Wall -Wextra -Isrc/darwin
DARWIN_LDFLAGS := -arch x86_64 -platform_version macos 10.15 10.15 -no_uuid
DARWIN_HAVE := $(and $(DARWIN_LLD),$(shell command -v $(DARWIN_CC) 2>/dev/null))
# $(call DARWIN_BUILD,output,recipe-when-toolchain-present)
DARWIN_BUILD = @mkdir -p $(dir $@); if [ -n "$(DARWIN_HAVE)" ]; then $(2); \
	else echo "note: clang/ld64.lld not found, $(notdir $@) left out"; : > $@; fi

$(DARWIN_DIR)/%.o: src/darwin/%.c src/darwin/mini.h
	$(call DARWIN_BUILD,$@,$(DARWIN_CC) $(DARWIN_CFLAGS) -c $< -o $@)

$(DARWIN_ROOT)/usr/lib/dyld: $(DARWIN_DIR)/dyld.o
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -e _dyld_start \
		-pagezero_size 0x7ff000000000 -o $@ $<)
$(DARWIN_ROOT)/usr/lib/libSystem.B.dylib: $(DARWIN_DIR)/libsystem.o
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -dylib \
		-install_name /usr/lib/libSystem.B.dylib -o $@ $<)
$(DARWIN_ROOT)/usr/lib/libgreet.dylib: $(DARWIN_DIR)/libgreet.o $(DARWIN_ROOT)/usr/lib/libSystem.B.dylib
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -dylib -install_name /usr/lib/libgreet.dylib \
		-o $@ $^)
$(DARWIN_ROOT)/usr/lib/libwrap.dylib: $(DARWIN_DIR)/libwrap.o $(DARWIN_ROOT)/usr/lib/libSystem.B.dylib \
		$(DARWIN_ROOT)/usr/lib/libgreet.dylib
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -dylib -install_name /usr/lib/libwrap.dylib \
		-syslibroot $(DARWIN_ROOT) -reexport_library $(DARWIN_ROOT)/usr/lib/libgreet.dylib \
		-o $@ $< $(DARWIN_ROOT)/usr/lib/libSystem.B.dylib)

# Link-time stand-ins (what an SDK's .tbd files are): same install names, but
# libwrap defines everything itself, so programs bind to libwrap by ordinal and
# the real, re-exporting libwrap.dylib has to resolve through libgreet at run time.
$(DARWIN_LINKROOT)/usr/lib/libwrap.dylib: $(DARWIN_DIR)/libwrap_stub.o
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -dylib -install_name /usr/lib/libwrap.dylib \
		-o $@ $<)
$(DARWIN_LINKROOT)/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation: \
		$(DARWIN_DIR)/libfoundation_stub.o
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) $(DARWIN_LDFLAGS) -dylib -install_name \
		/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation -o $@ $<)

DARWIN_LINK = $(DARWIN_LLD) $(DARWIN_LDFLAGS) -syslibroot $(DARWIN_LINKROOT)
DARWIN_SYSTEM := $(DARWIN_ROOT)/usr/lib/libSystem.B.dylib
$(DARWIN_ROOT)/bin/darwin-hello: $(DARWIN_DIR)/hello.o $(DARWIN_SYSTEM)
	$(call DARWIN_BUILD,$@,$(DARWIN_LINK) -o $@ $^)
$(DARWIN_ROOT)/bin/darwin-fileio: $(DARWIN_DIR)/fileio.o $(DARWIN_SYSTEM)
	$(call DARWIN_BUILD,$@,$(DARWIN_LINK) -o $@ $^)
# Chained fixups (LC_DYLD_CHAINED_FIXUPS) instead of classic rebase/bind opcodes.
$(DARWIN_ROOT)/bin/darwin-argv: $(DARWIN_DIR)/argv.o $(DARWIN_SYSTEM)
	$(call DARWIN_BUILD,$@,$(DARWIN_LLD) -arch x86_64 -platform_version macos 12.0 12.0 -no_uuid \
		-fixup_chains -o $@ $^)
$(DARWIN_ROOT)/bin/darwin-dyn: $(DARWIN_DIR)/dyn.o $(DARWIN_LINKROOT)/usr/lib/libwrap.dylib \
		$(DARWIN_SYSTEM)
	$(call DARWIN_BUILD,$@,$(DARWIN_LINK) -U _optional_symbol -U _optional_data -o $@ $^)
# Needs Foundation, which MergedOS does not provide: exercises the missing-library report.
$(DARWIN_ROOT)/bin/darwin-needs-foundation: $(DARWIN_DIR)/needs_foundation.o \
		$(DARWIN_LINKROOT)/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation \
		$(DARWIN_SYSTEM)
	$(call DARWIN_BUILD,$@,$(DARWIN_LINK) -o $@ $^)

DARWIN_BINS := $(addprefix $(DARWIN_ROOT)/,usr/lib/dyld usr/lib/libSystem.B.dylib \
	usr/lib/libgreet.dylib usr/lib/libwrap.dylib bin/darwin-hello bin/darwin-fileio \
	bin/darwin-argv bin/darwin-dyn bin/darwin-needs-foundation)

# A real Windows x64 console program against the MinGW-w64 C runtime, when the
# cross compiler is installed. Without it an empty file is produced and the
# kernel reports the check as skipped.
MINGW_CC ?= x86_64-w64-mingw32-gcc
$(BUILD)/guest/win_hello.exe: src/guest/win_hello.c
	@mkdir -p $(dir $@)
	@if command -v $(MINGW_CC) >/dev/null 2>&1; then \
		$(MINGW_CC) -O2 -s -Wall -o $@ $<; \
	else echo "note: $(MINGW_CC) not found, bin/win_hello.exe left out"; : > $@; fi
GUEST_BINS += $(BUILD)/guest/win_hello.exe
# 32-bit PE for the Wine WoW64 check (the OS stays 64-bit; docs/WINE_STACK.md).
MINGW32_CC ?= i686-w64-mingw32-gcc
$(BUILD)/guest/win32_hello.exe: src/guest/win32_hello.c
	@mkdir -p $(dir $@)
	@if command -v $(MINGW32_CC) >/dev/null 2>&1; then \
		$(MINGW32_CC) -O2 -s -Wall -static-libgcc -o $@ $<; \
	else echo "note: $(MINGW32_CC) not found, bin/win32_hello.exe left out"; : > $@; fi
GUEST_BINS += $(BUILD)/guest/win32_hello.exe

# Optional real third-party Windows programs, e.g. Wine's x86_64-windows
# builtins: `make WINE_EXE_DIR=.../wine/x86_64-windows` copies them, unmodified,
# into the ramdisk as bin/wine/*.exe. Not part of the self-test.
WINE_EXE_DIR ?=
WINE_EXES := $(if $(WINE_EXE_DIR),$(addprefix $(BUILD)/guest/wine/,hostname.exe whoami.exe))
$(BUILD)/guest/wine/%.exe: $(WINE_EXE_DIR)/%.exe $(BUILD)/guest/wine.stamp
	@mkdir -p $(dir $@)
	cp $< $@
# Remembers WINE_EXE_DIR, so changing or dropping it rebuilds the ramdisk.
$(BUILD)/guest/wine.stamp: FORCE
	@mkdir -p $(dir $@)
	@echo "$(WINE_EXE_DIR)" | cmp -s - $@ || { echo "$(WINE_EXE_DIR)" > $@; rm -rf $(BUILD)/guest/wine; }
GUEST_BINS += $(BUILD)/guest/wine.stamp $(WINE_EXES)

# ---- Wine's PE DLLs as a separate boot module ---------------------------------
#
# `make wine` fetches Debian/Ubuntu's libwine package with apt-get download,
# unpacks it with dpkg-deb into its own empty directory and copies a chosen set
# of x86_64-windows PE files (debug sections stripped) and NLS tables into
# build/wine/wine.tar, laid out as C:\windows\system32. Nothing from it is
# compiled in, committed, or run on the host: the archive is handed to QEMU as
# a Multiboot module (-initrd) and only ever executed inside MergedOS, on the
# NT personality with MergedOS's own ntdll. Every test that needs it skips
# when the archive is missing.
WINE_DIR   := $(BUILD)/wine
WINE_TAR   := $(WINE_DIR)/wine.tar
WINE_PKG   ?= libwine
WINE_STRIP ?= x86_64-w64-mingw32-strip
WINE_PE    := kernel32.dll kernelbase.dll ucrtbase.dll msvcrt.dll advapi32.dll sechost.dll \
	cmd.exe reg.exe hostname.exe whoami.exe
WINE_NLS   := locale.nls l_intl.nls c_437.nls c_1252.nls c_20127.nls normnfc.nls normnfd.nls normidna.nls sortdefault.nls

.PHONY: wine wine-optional wine-linux
wine: $(WINE_TAR)

# Never fails: tests run without Wine when it cannot be fetched.
wine-optional:
	@[ -f $(WINE_TAR) ] || $(MAKE) -s wine >/dev/null 2>&1 || \
		echo "note: Wine DLLs not available (make wine failed); NT Wine checks will be skipped"

$(WINE_TAR): Makefile
	@rm -rf $(WINE_DIR)/pkg $(WINE_DIR)/stage
	@mkdir -p $(WINE_DIR)/deb $(WINE_DIR)/pkg $(WINE_DIR)/stage/windows/system32
	@ls $(WINE_DIR)/deb/*.deb >/dev/null 2>&1 || (cd $(WINE_DIR)/deb && apt-get download $(WINE_PKG))
	dpkg-deb -x $$(ls $(WINE_DIR)/deb/*.deb | head -n 1) $(WINE_DIR)/pkg
	@pe=$$(find $(WINE_DIR)/pkg -type d -name x86_64-windows | head -n 1); \
	 nls=$$(find $(WINE_DIR)/pkg -type d -name nls | head -n 1); \
	 strip=$$(command -v $(WINE_STRIP) || echo cp); \
	 for f in $(WINE_PE); do \
		if [ "$$strip" = cp ]; then cp "$$pe/$$f" $(WINE_DIR)/stage/windows/system32/; \
		else $$strip --strip-debug -o $(WINE_DIR)/stage/windows/system32/$$f "$$pe/$$f"; fi || exit 1; \
	 done; \
	 for f in $(WINE_NLS); do cp "$$nls/$$f" $(WINE_DIR)/stage/windows/system32/ || exit 1; done
	tar --format=ustar --owner=0 --group=0 -cf $@.tmp -C $(WINE_DIR)/stage windows
	@mv $@.tmp $@
	@echo "built $@ ($$(($$(stat -c %s $@) / 1024)) KiB)"

# ---- TLS for Pocket Web -------------------------------------------------------
#
# Mbed TLS (Apache-2.0 OR GPL-2.0-or-later) is fetched from its GitHub release,
# checked by SHA-256, and linked with musl into one static ring-3 program,
# /bin/webtls. Nothing from it is committed or linked into the kernel. The CA
# certificates are the build host's ca-certificates bundle. docs/BROWSER.md.
MBEDTLS_VER := 3.6.8
MBEDTLS_SHA := bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
MBEDTLS_URL := https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-$(MBEDTLS_VER)/mbedtls-$(MBEDTLS_VER).tar.bz2
CA_BUNDLE   ?= /etc/ssl/certs/ca-certificates.crt
TLS_DIR     := $(BUILD)/webtls
TLS_SRC     := $(TLS_DIR)/mbedtls-$(MBEDTLS_VER)
TLS_BIN     := $(TLS_DIR)/webtls
TLS_CA      := $(TLS_DIR)/ca.der
TLS_CFLAGS  := -std=gnu11 -Os -static -fno-pie -no-pie -ffunction-sections -fdata-sections \
	-fno-asynchronous-unwind-tables -fcf-protection=none -I. -Isrc/webtls \
	-DMBEDTLS_CONFIG_FILE='"webtls_config.h"'

$(TLS_DIR)/mbedtls-$(MBEDTLS_VER).tar.bz2:
	@mkdir -p $(TLS_DIR)
	curl -fsSL -o $@.tmp $(MBEDTLS_URL)
	echo "$(MBEDTLS_SHA)  $@.tmp" | sha256sum -c -
	@mv $@.tmp $@

# The library compiles in its own directory, the helper against its headers.
$(TLS_BIN): $(TLS_DIR)/mbedtls-$(MBEDTLS_VER).tar.bz2 src/webtls/webtls.c src/webtls/webtls.h \
		src/webtls/webtls_config.h
	@rm -rf $(TLS_SRC) $(TLS_DIR)/obj && mkdir -p $(TLS_DIR)/obj
	tar -xjf $< -C $(TLS_DIR)
	for f in $(TLS_SRC)/library/*.c; do \
		$(MUSL_CC) $(TLS_CFLAGS) -I$(TLS_SRC)/include -I$(TLS_SRC)/library \
			-c "$$f" -o $(TLS_DIR)/obj/$$(basename "$$f" .c).o || exit 1; \
	done
	$(MUSL_CC) $(TLS_CFLAGS) $(WARNINGS) -I$(TLS_SRC)/include -s -Wl,--gc-sections \
		-Wl,--build-id=none -Wl,-z,noexecstack -o $@ src/webtls/webtls.c $(TLS_DIR)/obj/*.o

$(TLS_CA): $(CA_BUNDLE) tools/ca_bundle.py
	@mkdir -p $(dir $@)
	$(PYTHON) tools/ca_bundle.py $< $@

.PHONY: webtls webtls-optional
webtls: $(TLS_BIN) $(TLS_CA)

# Never fails: without musl-gcc or the download, https says it is unavailable.
webtls-optional:
	@$(MAKE) -s webtls || { rm -f $(TLS_BIN); \
		echo "note: TLS helper not built (needs musl-gcc and the Mbed TLS release): no https"; }

# The boot module QEMU / GRUB hand to the kernel: MergedOS's ntdll runtime
# (sys/ntrt.bin, user space, loaded per NT process) plus Wine's DLLs when
# `make wine` has fetched them. Module frames are not kernel footprint.
USER_TAR := $(BUILD)/boot/user.tar

$(USER_TAR): $(NTRT_BIN) $(BUILD)/guest/win32_hello.exe $(BUILD)/guest/winegui.linux FORCE | wine-optional webtls-optional
	@rm -rf $(BUILD)/boot/stage && mkdir -p $(BUILD)/boot/stage/sys $(BUILD)/boot/stage/windows $(BUILD)/boot/stage/bin $(BUILD)/boot/stage/usr/share/webtls
	@[ -d $(WINE_DIR)/stage/windows ] && cp -a $(WINE_DIR)/stage/windows/. $(BUILD)/boot/stage/windows/ || true
	@cp $(NTRT_BIN) $(BUILD)/boot/stage/sys/ntrt.bin
	@cp $(BUILD)/guest/winegui.linux $(BUILD)/boot/stage/bin/
	@[ -s $(BUILD)/guest/win32_hello.exe ] && cp $(BUILD)/guest/win32_hello.exe $(BUILD)/boot/stage/bin/ || true   # 32-bit PE for the WoW64 check (module: not footprint)
	@[ ! -s $(TLS_BIN) ] || { cp $(TLS_BIN) $(BUILD)/boot/stage/bin/ && cp $(TLS_CA) $(BUILD)/boot/stage/usr/share/webtls/; }
	@tar --format=ustar --owner=0 --group=0 -cf $@.tmp -C $(BUILD)/boot/stage sys windows bin usr
	@mv $@.tmp $@

.PHONY: FORCE
FORCE:

.PHONY: guests
guests: $(GUEST_BINS)

IMAGE_DEPS := $(GUEST_BINS) tools/mkimage.py src/guest/Hello.app/Contents/Info.plist

$(INITRD): $(IMAGE_DEPS)
	$(PYTHON) tools/mkimage.py initrd --guest-dir $(BUILD)/guest --src-dir src/guest --out $@

# The sysroot module: the host's glibc and musl runtimes plus the dynamic test
# programs and a distribution BusyBox, as a ustar archive loaded as a boot
# module (qemu -initrd). Merged under / by the kernel, read-only. Not in the
# kernel image, so it does not count towards the kernel footprint.
SYSROOT := $(BUILD)/sysroot.tar
$(SYSROOT): $(DYN_BINS) $(DARWIN_BINS) tools/mkimage.py
	$(PYTHON) tools/mkimage.py sysroot --guest-dir $(BUILD)/guest --src-dir src/guest --out $@

.PHONY: sysroot
sysroot: $(SYSROOT)

$(BUILD)/fixtures/.stamp: $(IMAGE_DEPS)
	@rm -rf $(BUILD)/fixtures
	$(PYTHON) tools/mkimage.py fixtures --guest-dir $(BUILD)/guest --src-dir src/guest \
		--out $(BUILD)/fixtures
	@touch $@

# ---- host tools and tests ----------------------------------------------------

.PHONY: tools
tools: $(BUILD)/host/mpkg

$(BUILD)/host/mpkg: tools/mpkg.c $(SHARED_C)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) -o $@ tools/mpkg.c $(SHARED_C)

$(BUILD)/host/run_tests: $(TEST_C) $(SHARED_C) $(UI_C) $(wildcard tests/*.h) $(BUILD)/guest/wl_comp.linux
	@mkdir -p $(dir $@)
	$(HOSTCC) $(HOST_CFLAGS) $(HOST_SAN) -DFIXTURE_DIR=\"$(BUILD)/fixtures\" \
		-DWL_COMP_BIN=\"$(BUILD)/guest/wl_comp.linux\" \
		-DDARWIN_ROOT=\"$(DARWIN_ROOT)\" \
		-o $@ $(TEST_C) $(SHARED_C) $(UI_C)

.PHONY: test test-host test-boot test-disk test-e2e test-browser
test: test-host test-boot test-disk test-e2e test-browser

# Pocket Web in a 64 MiB machine against HTTP(S) servers on the host (docs/BROWSER.md).
test-browser: $(KERNEL_ELF32) $(TLS_BIN) $(TLS_CA) $(USER_TAR)
	QEMU=$(QEMU) $(PYTHON) tools/browser-test.py $(KERNEL_ELF32) $(USER_TAR) \
		$(or $(BROWSER_SHOT),$(BUILD)/browser.png) $(HTTPS_SHOT)

test-host: $(BUILD)/host/run_tests $(BUILD)/fixtures/.stamp $(DARWIN_BINS)
	$(BUILD)/host/run_tests

test-boot: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	QEMU=$(QEMU) QEMU_MEM=$(QEMU_MEM) BOOT_MODULE=$(USER_TAR) SYSROOT=$(SYSROOT) tools/boot-test.sh $(KERNEL_ELF32)
	@if [ -f $(WINE_LX_TAR) ] || $(MAKE) -s wine-linux >/dev/null 2>&1; then \
		QEMU=$(QEMU) BOOT_MODULE=$(USER_TAR) SYSROOT=$(SYSROOT) WINE_MODULE=$(WINE_LX_TAR) \
			tools/boot-test.sh $(KERNEL_ELF32) 512; \
	else echo "boot-test: Wine module not available (make wine-linux failed): Wine run skipped"; fi

# Wine's notepad.exe on the desktop (make wine-linux; slow without KVM, so not part of `test`).
.PHONY: test-wine-gui
test-wine-gui: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	@$(MAKE) -s wine-linux
	QEMU=$(QEMU) $(PYTHON) tools/wine-gui-test.py $(KERNEL_ELF32) $(SYSROOT),$(USER_TAR),$(WINE_LX_TAR) $(WINE_SHOT)

# Install onto an emulated dual-boot IDE disk; prove existing partitions are untouched.
test-disk: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	QEMU=$(QEMU) PYTHON=$(PYTHON) BOOT_MODULE=$(USER_TAR) SYSROOT=$(SYSROOT) tools/disk-test.sh $(KERNEL_ELF32)

# Wizard -> save -> reset -> login (wrong, then right password) -> saved desktop.
test-e2e: $(KERNEL_ELF32)
	QEMU=$(QEMU) $(PYTHON) tools/e2e-test.py $(KERNEL_ELF32)

# ---- running -----------------------------------------------------------------

QEMU_FLAGS := -m $(QEMU_MEM) -no-reboot \
	-device isa-debug-exit,iobase=0xf4,iosize=0x04 -device virtio-rng-pci

.PHONY: run run-serial
MODULE_INITRD = -initrd $(SYSROOT),$(USER_TAR)
run: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	$(QEMU) $(QEMU_FLAGS) -kernel $< $(MODULE_INITRD) -serial stdio -append "$(APPEND)"

run-serial: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	$(QEMU) $(QEMU_FLAGS) -kernel $< $(MODULE_INITRD) -display none -serial stdio -append "$(APPEND)"

# ---- bootable ISO --------------------------------------------------------------

.PHONY: iso
iso: $(ISO)

$(ISO): $(KERNEL_ELF) tools/grub.cfg $(USER_TAR) $(SYSROOT)
	@command -v grub-mkrescue >/dev/null || { echo "grub-mkrescue not found"; exit 1; }
	@rm -rf $(BUILD)/iso && mkdir -p $(BUILD)/iso/boot/grub
	cp $(KERNEL_ELF) $(BUILD)/iso/boot/mergedos.elf
	cp $(USER_TAR) $(BUILD)/iso/boot/user.tar
	cp $(SYSROOT) $(BUILD)/iso/boot/sysroot.tar
	cp tools/grub.cfg $(BUILD)/iso/boot/grub/grub.cfg
	grub-mkrescue -o $@ $(BUILD)/iso 2>/dev/null
	@echo "built $@"

.PHONY: clean
clean:
	rm -rf $(BUILD)

# ---- Wine's own Linux stack (loader, ntdll.so, wineserver, PE DLLs) -------------
# Fetched at build time, never committed, never run on the host; docs/WINE_STACK.md.
WINE_LX     := $(BUILD)/wine/lx
WINE_LX_TAR := $(BUILD)/wine/lx.tar
# What Wine's Wayland driver needs for windows (package names of Ubuntu 24.04).
WINE_GUI_PKGS := libwayland-client0 libffi8 libxkbcommon0 libxkbregistry0 libxml2 libicu74 libstdc++6 \
	zlib1g libfreetype6 libfontconfig1 libexpat1 libpng16-16t64 libbz2-1.0 libbrotli1 fonts-wine xkb-data
wine-linux: $(WINE_LX_TAR)
$(WINE_LX_TAR): tools/wine_pack.py
	@mkdir -p $(WINE_LX)/deb
	@ls $(WINE_LX)/deb/wine64_*.deb >/dev/null 2>&1 || \
		(cd $(WINE_LX)/deb && apt-get download wine64 libwine libz-mingw-w64 libunwind8 liblzma5 libgcc-s1 >/dev/null 2>&1)
	@ls $(WINE_LX)/deb/libwine_*_i386.deb >/dev/null 2>&1 || { dpkg --print-foreign-architectures | grep -q i386 || \
		{ dpkg --add-architecture i386 && apt-get update -qq >/dev/null 2>&1; }; \
		(cd $(WINE_LX)/deb && apt-get download libwine:i386 >/dev/null 2>&1) || \
		echo "note: libwine:i386 not available; the 32-bit (WoW64) checks will be skipped"; }
	@ls $(WINE_LX)/deb/xkb-data_*.deb >/dev/null 2>&1 || \
		(cd $(WINE_LX)/deb && apt-get download $(WINE_GUI_PKGS) >/dev/null 2>&1) || \
		{ rm -f $(WINE_LX)/deb/xkb-data_*.deb; echo "note: GUI libraries not available; no windows from Wine"; }
	@for d in $(WINE_LX)/deb/*.deb; do n=$$(basename $$d .deb); \
		[ -d $(WINE_LX)/x/$$n ] || { mkdir -p $(WINE_LX)/x/$$n && dpkg-deb -x $$d $(WINE_LX)/x/$$n; }; done
	WINE_ALL=1 $(PYTHON) tools/wine_pack.py $@ $$(command -v $(WINE_STRIP) || echo cp) $(WINE_LX)/x/*

# Windows Firefox for Wine (docs/WINE_STACK.md): a community build from
# conda-forge, fetched and checked at build time. Opt in: nothing else needs it.
FIREFOX_PKG := firefox-153.9.0esr-he7359fe_0.conda
FIREFOX_SHA := 338be4449ced91b4cad7a35d06e426a5401210bb22a67ac823636f64e889ce1e
FIREFOX_URL := https://conda.anaconda.org/conda-forge/win-64/$(FIREFOX_PKG)
FIREFOX_DIR := $(BUILD)/firefox
FIREFOX_TAR := $(FIREFOX_DIR)/firefox.tar

$(FIREFOX_DIR)/$(FIREFOX_PKG):
	@mkdir -p $(FIREFOX_DIR)
	curl -fsSL -o $@.tmp $(FIREFOX_URL)
	echo "$(FIREFOX_SHA)  $@.tmp" | sha256sum -c -
	@mv $@.tmp $@

# cryptbase.dll: Firefox needs it and Wine 9.0 has none (src/winshim/cryptbase.def).
$(FIREFOX_DIR)/cryptbase.dll: src/winshim/cryptbase.c src/winshim/cryptbase.def
	@mkdir -p $(dir $@)
	$(MINGW_CC) -Os -Wall -Wextra -shared -nostdlib -s -Wl,-e,DllMainCRTStartup -o $@ $^

.PHONY: firefox
firefox: wine-linux $(FIREFOX_TAR)
$(FIREFOX_TAR): $(FIREFOX_DIR)/$(FIREFOX_PKG) $(FIREFOX_DIR)/cryptbase.dll src/firefox/mergedos.js src/firefox/start.html tools/firefox_pack.py
	@rm -rf $(FIREFOX_DIR)/conda $(FIREFOX_DIR)/root
	@mkdir -p $(FIREFOX_DIR)/conda $(FIREFOX_DIR)/root
	$(PYTHON) -I -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' $< $(FIREFOX_DIR)/conda
	zstd -dqc $(FIREFOX_DIR)/conda/pkg-*.tar.zst | tar -x -C $(FIREFOX_DIR)/root
	$(PYTHON) tools/firefox_pack.py $@ $(FIREFOX_DIR)/root $(FIREFOX_DIR)/cryptbase.dll src/firefox/mergedos.js src/firefox/start.html

# Firefox's window on the desktop (slow without KVM; 3 GiB of guest RAM).
.PHONY: test-firefox
test-firefox: $(KERNEL_ELF32) $(USER_TAR) $(SYSROOT)
	@$(MAKE) -s firefox
	QEMU=$(QEMU) $(PYTHON) tools/firefox-test.py $(KERNEL_ELF32) $(SYSROOT),$(USER_TAR),$(WINE_LX_TAR),$(FIREFOX_TAR) $(FIREFOX_SHOT)

-include $(KDEPS)
