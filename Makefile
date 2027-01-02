# Novus OS - top-level Makefile (Milestone M2)
#
# Builds a freestanding UEFI PE32+ application (out/NOVUS.EFI) from the
# M2 source set, using the x86_64-w64-mingw32-gcc cross compiler with
# the MS ABI. fs/novusfs/ is on the include path (-Ifs/novusfs) so the
# kernel stage can pull in the filesystem header directly. On top of the
# M0 flow the image additionally links:
#   - the 16-bit AP trampoline (arch/x86_64/kernel/ap_trampoline.S):
#     assembled with -m16 into build/ap_trampoline.o, stripped to the
#     flat binary build/ap_trampoline.bin via objcopy, and embedded into
#     the image through the generated build/tramp_blob.S (.incbin blob
#     exporting ap_trampoline_bin / ap_trampoline_bin_end);
#   - the Rust static library from lib/novuslib-rs, built by cargo for
#     the x86_64-pc-windows-msvc target. That target emits COFF objects,
#     which the mingw PE linker consumes directly; the ELF objects of
#     x86_64-unknown-none cannot be linked into a PE image.
# 'make run' boots the image under QEMU with OVMF firmware.
#
# Usage:
#   make              build out/NOVUS.EFI
#   make cppcc        build the host-side C++11 -> NUC compiler
#   make cppcc-tools  build cppcc_to_win64, cppcc_to_linux and the C ABI library
#   make cppcc-demo   compile the M7 Hello program to out/cppcc/hello.nuc
#   make run          build, then boot the image in QEMU (MEM=4G by default)
#   make iso          build the bootable live ISO (out/novus-live.iso);
#                     prints the artifact again when it is already current
#   make iso-force    delete and rebuild the ISO unconditionally
#   make run-iso      build the ISO and boot it in QEMU as a CD-ROM
#   make iso-testapp  build out/novus-testapp.iso with /testapp published
#                     on the disc; `run` inside the shell can start its PE32
#   make run-testapp  boot that ISO in QEMU
#   make test-testapp verify the ISO contains every testapp file
#   make disk-img     build a bootable disk image (out/novus-disk.img)
#   make install      write that disk image to a device: DEVICE=/dev/sdX
#   make check        fast source checks (syntax, generated drift, cargo check)
#   make check-lint   clippy/rustfmt gate against the committed baseline
#   make precheck     pre-commit gate: environment, changed files, static
#                     analysis (incl. pointer bounds), file integrity, summary;
#                     the same five stages the CI Precheck workflow runs
#   make precheck-all the same five stages over the whole tracked tree
#   make smoke        300 s bounded QEMU boot of the live ISO
#   make pipeline     run check, check-lint, build and smoke in order
#   make module-list  list build modules, enable state and object counts
#   make modules      compile every enabled module's objects independently
#   make module-<name> compile one module, e.g. make module-kernel
#   make ENABLE_fs=0 all build without the fs module's sources
#   make core         build the core image without graphics/wm/apps/win32/novusd
#   make clean        remove build/, out/ and esp/
#
# The image targets (iso / run-iso / disk-img / install / novus-img) are
# defined in tools/tools.mk, which is included at the bottom of this file
# so that 'all' stays the default target.

# ---------------------------------------------------------------------------
# Toolchain
# ---------------------------------------------------------------------------
# Target architecture: x86_64 (default), arm64 and riscv64 (ports in progress).
#   make                       -> x86_64 out/NOVUS.EFI
#   make ARCH=arm64            -> ARM64 UEFI image + ELF under build/arm64/
#   make ARCH=riscv64          -> RISCV64 ELF under build/riscv64/
#   make arm64-efi / riscv64   -> port builds regardless of ARCH
#   make check-portability     -> AArch64 portability gate only
#   make check-riscv64         -> RISCV64 portability gate only
#   make arm64-iso             -> out/novus-arm64.iso (UEFI El Torito)
#   make riscv64-iso           -> out/novus-riscv64.iso (ELF payload)
#   make ARCH=loongarch        -> LoongArch (LA64) ELF + exception table
#   make loongarch-iso         -> out/novus-loongarch.iso (PE32+ payload)
#   make arm64-boot            -> boot the ARM64 image under EDK2 in QEMU
#   make loongarch-boot        -> boot the LoongArch image under EDK2 in QEMU
ARCH ?= x86_64
ifeq ($(filter $(ARCH),x86_64 arm64 riscv64 loongarch),)
$(error unsupported ARCH=$(ARCH); expected x86_64, arm64, riscv64 or loongarch)
endif

# Server edition: an image with no graphics stack at all (NovusDisplay, GUI,
# Novus-WM, DWM and Win32 are compiled out). The console is the VGA text
# mode plane (80x25, 0xB8000, pure text - no fonts, no framebuffer) with the
# serial line mirrored, and a PS/2 keyboard for input.
#   make server        -> out/novus-server.iso
SERVER ?= 0
ifeq ($(SERVER),1)
  ENABLE_graphics := 0
  ENABLE_wm := 0
  ENABLE_win32 := 0
  ENABLE_novusd := 0
endif

# Cross toolchain prefix; override on the command line with CROSS=<prefix>.
CROSS ?= x86_64-w64-mingw32-
CC := $(CROSS)gcc
CXX := $(CROSS)g++
OBJCOPY := $(CROSS)objcopy
WINDRES := $(CROSS)windres

# Fail early with a clear message when the x86_64 cross compiler is missing.
# The ARCH=arm64 / riscv64 / loongarch ports use clang/lld directly and never
# need mingw-w64.
ifeq ($(ARCH),x86_64)
ifeq ($(shell command -v $(CC) 2>/dev/null),)
ifeq ($(strip $(MAKECMDGOALS)),)
$(error $(CC) not found in PATH. Install the mingw-w64 x86-64 cross toolchain (e.g. package gcc-mingw-w64-x86-64) or set CROSS=<toolchain-prefix>.)
else ifneq ($(filter-out clean modules module-list module-% cppcc cppcc-demo cppcc-cabi cppcc-to-win64 cppcc-to-linux cppcc-tools check-host \
          precheck precheck-all precheck-env precheck-changes precheck-static precheck-files precheck-summary \
          arm64-efi arm64 check-portability riscv64-efi riscv64 check-riscv64 \
          loongarch-efi loongarch check-loongarch loongarch-boot arm64-boot \
          arm64-iso riscv64-iso loongarch-iso check-port-iso \
          help phone-fastboot phone-recovery phone-all phonekit-selftest \
          ci-host,$(MAKECMDGOALS)),)
$(error $(CC) not found in PATH. Install the mingw-w64 x86-64 cross toolchain (e.g. package gcc-mingw-w64-x86-64) or set CROSS=<toolchain-prefix>.)
endif
endif
endif

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
# M1 reads a plain shell-style defconfig directly. A full Kconfig parser
# with a menuconfig front-end is planned for a later milestone; keep
# configs/novus_defconfig in sync with the top-level Kconfig file.
-include configs/novus_defconfig

# Host-side resource paths (OVMF, build and output directories). Every value
# is overridable, so a host installation can be relocated without editing
# any launcher or recipe. See configs/host_paths.mk.
-include configs/host_paths.mk

# Reproducible builds: __DATE__/__TIME__ in the kernel sources would make
# every rebuild differ. GCC honours SOURCE_DATE_EPOCH, so pin it here;
# override it (or the environment variable) to stamp a real release date.
SOURCE_DATE_EPOCH ?= 1767225600
export SOURCE_DATE_EPOCH

# When enabled, `make run` also builds and stages the C++98 smoke program.
CPPCC_RUN_DEP := $(if $(filter y,$(CONFIG_USER_CPPCC)),cppcc-demo,)

# Guest memory handed to QEMU by 'make run'.
MEM ?= 4G

# When set to 1, the kernel performs a one-shot HTTPS probe at boot (logged to
# the serial console) for end-to-end verification against a local updatesrv.
E2E ?= 0

# DEBUG=1 produces a diagnostic image: verbose console plus crash dumps on a
# FAT32 volume named DEBUG_FAT32. Release builds leave dump code out entirely.
DEBUG ?= 0

# Late PAT reprogramming is an optional speed-up. On some firmware the
# CR4.PAT write / framebuffer invalidation path stops the boot before the
# kernel stage, so keep it opt-in; pass PATLATE=1 to try it on known-good
# hardware.
PATLATE ?= 0

# ---------------------------------------------------------------------------
# Sources and flags
# ---------------------------------------------------------------------------
# Source list is pinned for M2; extend it in later milestones.
SRC := arch/x86_64/boot/main.c \
       arch/x86_64/boot/stage3.c \
       arch/x86_64/boot/scanout.c \
       kernel/kmain.c \
       drivers/usb/xhci/usblog.c \
       drivers/gpu/drm/fbcon.c \
       kernel/klog.c \
       kernel/klog_store.c \
       kernel/hwcap.c \
       kernel/hwcap_probe.c \
       drivers/gpu/drm/vga.c \
       kernel/serial.c \
       kernel/panic.c \
       kernel/novuslib.c \
       kernel/shared_mem.c \
       kernel/pmm.c \
       kernel/mm.c \
       kernel/vmm.c \
       kernel/heap.c \
       kernel/meminject.c \
       kernel/stackcanary.c \
       kernel/uid.c \
       kernel/prog.c \
       kernel/svc.c \
       kernel/lapic.c \
       kernel/smp.c \
       kernel/gdt.c \
       kernel/idt.c \
        kernel/irq.c \
        kernel/acpi.c \
        kernel/touchpad.c \
        drivers/usb/hid/i2c_hid.c \
        drivers/audio/hda.c \
        drivers/usb/hid/hid.c \
        kernel/power.c \
    kernel/trap.c \
    kernel/bsod.c \
    kernel/debug_dump.c \
    kernel/components.c \
    kernel/terms.c \
    kernel/session.c \
    kernel/con.c \
    kernel/gfxstub.c \
    kernel/sync.c \
    kernel/pci_msi.c \
    kernel/boot_cfg.c \
    kernel/hotkey_cfg.c \
    kernel/notify_cfg.c \
    kernel/boot_menu.c \
    kernel/sched.c \
       kernel/clock.c \
       kernel/irqctx.c \
       kernel/signal.c \
       kernel/workqueue.c \
       kernel/vm.c \
       kernel/nuc.c \
       kernel/pe.c \
       kernel/pe_exports.c \
       kernel/win32.c \
       kernel/pe32.c \
       kernel/wow32.c \
       kernel/blkdev.c \
         drivers/storage/ahci/ahci.c \
         drivers/storage/nvme/nvme.c \
         drivers/storage/ahci/ide.c \
         drivers/usb/xhci/usb.c \
         drivers/usb/hid/hid_boot.c \
         drivers/usb/xhci/uhci.c \
         drivers/usb/ehci/ehci.c \
       kernel/gpt.c \
       kernel/nksym.c \
       graphics/nd_font.c \
       graphics/nd_ttf.c \
       graphics/nd_font_uni.c \
       graphics/nd_ime_dict.c \
       graphics/nd_ime.c \
       graphics/nd_core.c \
       graphics/nd_liquid.c \
       graphics/nd_hal.c \
       graphics/nd_multimon.c \
       graphics/nd_boot.c \
       graphics/nd_oemlogo.c \
       graphics/nd_input.c \
       graphics/nd_jpeg.c \
       graphics/nd_wallpaper.c \
       graphics/nd_icon.c \
       graphics/nvgui.c \
       graphics/nd_theme.c \
       graphics/nd_dock.c \
       graphics/nd_hotkey.c \
       graphics/nd_lang.c \
       graphics/nd_lang_dict.c \
       graphics/nd_demo.c \
       graphics/nd_notify.c \
       kernel/ipc.c \
       kernel/apps.c \
kernel/sysapps.c \
       kernel/install.c \
       kernel/lang.c \
       kernel/mountcfg.c \
       kernel/media_event.c \
       kernel/sysinfo.c \
       kernel/service_mgr.c \
       kernel/devtab.c \
       kernel/rtc.c \
       kernel/pci.c \
       drivers/gpu/drm/gpu.c \
       drivers/gpu/drm/gpu_intel.c \
       drivers/gpu/drm/intel_backlight.c \
       drivers/gpu/drm/gpu2d.c \
       drivers/gpu/drm/gfx3d.c \
       drivers/gpu/drm/ncgl.c \
drivers/gpu/drm/nvgpu.c \
       drivers/gpu/drm/vidmem.c \
       drivers/gpu/drm/crtc.c \
       kernel/dwmsys.c \
       drivers/net/net.c \
       drivers/net/net_dhcp.c \
       drivers/net/net_tcp.c \
       drivers/net/net_dns.c \
       drivers/net/net_ntp.c \
       drivers/net/net_ncsi.c \
       drivers/net/net_ids.c \
       drivers/net/net_e1000.c \
       drivers/net/net_igb.c \
       drivers/net/net_virtio.c \
       drivers/net/net_rtl8139.c \
       drivers/net/net_rtl8168.c \
       drivers/net/net_ne2k.c \
       drivers/net/net_wifi.c \
       drivers/net/net_http.c \
       drivers/net/net_http3.c \
       drivers/net/net_proto.c \
       drivers/net/net_ftp.c \
       drivers/net/net_smb.c \
       wm/novus-wm/nwm.c \
       wm/novus-wm/nwm_demo.c \
       fs/novusfs/super.c \
       fs/novusfs/balloc.c \
       fs/novusfs/inode.c \
       fs/novusfs/dir.c \
       fs/novusfs/wal.c \
       fs/novusfs/merkle.c \
       fs/novusfs/novusfs.c \
       fs/novusfs/rootfs.c \
       fs/vfs.c \
    fs/procfs.c \
    fs/devfs.c \
       fs/vfs_mount.c \
       fs/exfat/exfat.c \
       fs/fat/fat.c \
       fs/fat/vfs_fat.c \
       fs/iso9660/iso9660.c \
       fs/iso9660/vfs_iso9660.c \
       fs/ext4/volume.c \
       fs/ext4/alloc.c \
       fs/ext4/csum.c \
       fs/ext4/mount.c \
       fs/ext4/format.c \
       fs/ext4/inode.c \
       fs/ext4/dir.c \
       fs/ext4/vfs_ext4.c \
       fs/ntfs/ntfs_core.c \
       fs/ntfs/lznt1.c \
       fs/ntfs/ntfs_dir.c \
       fs/ntfs/ntfs_format.c \
       fs/ntfs/ntfs_selftest.c \
       fs/ntfs/vfs_ntfs.c \
       security/nkm/nkm.c \
       security/novu/novu_verify.c \
       security/novu/novu_queue.c \
       security/novu/novu_index.c \
       security/novu/novu_delta.c \
       security/novu/novu_manifest.c \
       security/novu/novu_service.c \
       security/novu/novu_apply.c \
       security/novu/cabundle.c \
       security/tls/aes.c \
       security/tls/gcm.c \
       security/tls/hkdf.c \
       security/tls/x25519.c \
       security/tls/asn1.c \
       security/tls/chacha20poly1305.c \
       security/tls/rsa.c \
       security/tls/p256.c \
       security/tls/p384.c \
       security/tls/sha512.c \
       security/tls/csprng.c \
       security/tls/x509.c \
       security/tls/hmac.c \
       security/tls/prf.c \
       security/tls/chain.c \
       security/tls/record.c \
       security/tls/tls13_keys.c \
       security/tls/tls13_msg.c \
       security/tls/tls13_client.c \
       security/tls/tls12_client.c \
       security/ssh/ssh_server.c

# The QEMU test CA is trusted ONLY in an E2E build. Production images carry
# the real vendor root set alone (security/novu/cabundle.c).
ifeq ($(E2E),1)
SRC += security/novu/cabundle_e2e.c
endif

# Assembly sources. Uppercase .S (case-sensitive) makes gcc run the C
# preprocessor over the file first; gcc invokes the assembler itself.
ASM_SRC := arch/x86_64/kernel/entry.S arch/x86_64/kernel/trap.S arch/x86_64/kernel/chkstk.S \
           graphics/nd_font_builtin.S

# Explicit module registry. Included after SRC/ASM_SRC are assembled and
# before OBJS is derived, so ENABLE_* switches and per-module targets apply
# to the same source set the kernel image links.
include tools/modules.mk

INC := -Iarch/x86_64/include -Iinclude -Ikernel \
       -Idrivers/usb/xhci -Idrivers/usb/hid -Idrivers/usb/ehci -Idrivers/storage/ahci \
       -Idrivers/storage/nvme -Idrivers/net -Idrivers/gpu/drm -Idrivers/audio \
       -Igraphics -Iwm/novus-wm -Ifs/novusfs -Ifs \
       -Ifs/fat -Ifs/iso9660 -Ifs/ext4 -Ifs/ntfs -Ifs/exfat -Ilib \
       -Isecurity/nkm -Isecurity/novu -Isecurity/tls -Isecurity/ssh -Ibuild

# Freestanding UEFI environment: no libc, no host runtime, no PIC, no Red
# Zone (interrupts may clobber it), small code model, 16-bit wchar_t to
# match EFI CHAR16. Stack protection is chosen below from the Kconfig
# switch: with CONFIG_NOVUS_STACK_CANARY=y the kernel gets real compiler
# instrumentation plus the runtime in kernel/stackcanary.c.
CFLAGS := $(INC) -ffreestanding -fno-builtin -fno-pic \
          -fshort-wchar -mno-red-zone -mcmodel=small -O2 -g -Wall -Wextra \
          -MMD -MP

ifeq ($(CONFIG_NOVUS_STACK_CANARY),y)
CFLAGS += -fstack-protector-strong -mstack-protector-guard=global
else
CFLAGS += -fno-stack-protector
endif

# Kconfig-derived preprocessor switches: config 'y' becomes 1, 'n'/unset
# becomes 0, so sources can test them with #if CONFIG_NOVUS_XXX.
# ENABLE_* is authoritative: a disabled module gets a 0 macro even when the
# defconfig still says y, otherwise guarded kernel code keeps calling symbols
# whose sources were dropped from SRC.
NOVUS_CFG_DISPLAY := $(if $(filter 1,$(ENABLE_graphics)),$(CONFIG_NOVUS_DISPLAY),n)
NOVUS_CFG_GUI     := $(if $(filter 1,$(ENABLE_graphics)),$(CONFIG_NOVUS_GUI),n)
NOVUS_CFG_WM      := $(if $(filter 1,$(ENABLE_wm)),$(CONFIG_NOVUS_WM),n)
NOVUS_CFG_DWM     := $(if $(filter 1,$(ENABLE_graphics)),$(if $(filter 1,$(ENABLE_apps)),$(CONFIG_NOVUS_DWM),n),n)
NOVUS_CFG_DWM_HW  := $(if $(filter y,$(NOVUS_CFG_DWM)),$(CONFIG_NOVUS_DWM_HW),n)
NOVUS_CFG_WIN32   := $(if $(filter 1,$(ENABLE_win32)),$(CONFIG_NOVUS_WIN32),n)
NOVUS_CFG_APPS    := $(if $(filter 1,$(ENABLE_apps)),y,n)
NOVUS_CFG_NOVUSD  := $(if $(filter 1,$(ENABLE_apps)),$(if $(filter 1,$(ENABLE_novusd)),y,n),n)

CFLAGS += -DCONFIG_NOVUS_A_CORE_DISABLE=$(if $(filter y,$(CONFIG_NOVUS_A_CORE_DISABLE)),1,0) \
          -DCONFIG_NOVUS_SMP=$(if $(filter y,$(CONFIG_NOVUS_SMP)),1,0) \
          -DCONFIG_NOVUS_NOVUSFS=$(if $(filter y,$(CONFIG_NOVUS_NOVUSFS)),1,0) \
          -DCONFIG_NOVUS_WAL=$(if $(filter y,$(CONFIG_NOVUS_WAL)),1,0) \
          -DCONFIG_NOVUS_MERKLE=$(if $(filter y,$(CONFIG_NOVUS_MERKLE)),1,0) \
          -DCONFIG_NOVUS_NKM=$(if $(filter y,$(CONFIG_NOVUS_NKM)),1,0) \
          -DCONFIG_NOVUS_INSTALLER=$(if $(filter y,$(CONFIG_NOVUS_INSTALLER)),1,0) \
          -DCONFIG_NOVUS_SCHED=$(if $(filter y,$(CONFIG_NOVUS_SCHED)),1,0) \
          -DCONFIG_NOVUS_IRQ=$(if $(filter y,$(CONFIG_NOVUS_IRQ)),1,0) \
          -DCONFIG_NOVUS_SMEP_SMAP=$(if $(filter y,$(CONFIG_NOVUS_SMEP_SMAP)),1,0) \
          -DCONFIG_NOVUS_ASLR=$(if $(filter y,$(CONFIG_NOVUS_ASLR)),1,0) \
          -DCONFIG_NOVUS_STACK_CANARY=$(if $(filter y,$(CONFIG_NOVUS_STACK_CANARY)),1,0) \
          -DCONFIG_NOVUS_MEM_INJECT=$(if $(filter y,$(CONFIG_NOVUS_MEM_INJECT)),1,0) \
          -DCONFIG_NOVUS_TRAP_PF_SELFTEST=$(if $(filter y,$(CONFIG_NOVUS_TRAP_PF_SELFTEST)),1,0) \
          -DCONFIG_NOVUS_DISPLAY=$(if $(filter y,$(NOVUS_CFG_DISPLAY)),1,0) \
          -DCONFIG_NOVUS_GUI=$(if $(filter y,$(NOVUS_CFG_GUI)),1,0) \
          -DCONFIG_NOVUS_WM=$(if $(filter y,$(NOVUS_CFG_WM)),1,0) \
          -DCONFIG_NOVUS_DWM=$(if $(filter y,$(NOVUS_CFG_DWM)),1,0) \
          -DCONFIG_NOVUS_DWM_HW=$(if $(filter y,$(NOVUS_CFG_DWM_HW)),1,0) \
          -DCONFIG_NOVUS_GPU_RING_SELFTEST=$(if $(filter y,$(CONFIG_NOVUS_GPU_RING_SELFTEST)),1,0) \
          -DCONFIG_NOVUS_IPC=$(if $(filter y,$(CONFIG_NOVUS_IPC)),1,0) \
          -DCONFIG_NOVUS_PCI=$(if $(filter y,$(CONFIG_NOVUS_PCI)),1,0) \
          -DCONFIG_NOVUS_NET=$(if $(filter y,$(CONFIG_NOVUS_NET)),1,0) \
          -DCONFIG_NOVUS_NTP=$(if $(filter y,$(CONFIG_NOVUS_NTP)),1,0) \
          -DCONFIG_NOVUS_WIN32=$(if $(filter y,$(NOVUS_CFG_WIN32)),1,0) \
          -DCONFIG_NOVUS_APPS=$(if $(filter y,$(NOVUS_CFG_APPS)),1,0) \
          -DCONFIG_NOVUS_NOVUSD=$(if $(filter y,$(NOVUS_CFG_NOVUSD)),1,0) \
          -DCONFIG_NOVUS_SERVER=$(if $(filter 1,$(SERVER)),1,0) \
          -DCONFIG_NOVUS_INSTALLER_TEXT=$(if $(filter 1,$(SERVER)),1,0) \
          -DCONFIG_NOVUS_LOG_DEBUG=$(if $(filter y 1,$(CONFIG_NOVUS_LOG_DEBUG) $(E2E) $(DEBUG)),1,0) \
          -DNOVUS_DEBUG_DUMP=$(if $(filter 1,$(DEBUG)),1,$(if $(filter y,$(CONFIG_NOVUS_DEBUG_DUMP)),1,0)) \
          -DCONFIG_NOVUS_KLOG_SELFTEST=$(if $(filter y,$(CONFIG_NOVUS_KLOG_SELFTEST)),1,0) \
          -DCONFIG_NOVUS_FILEIO_SELFTEST=$(if $(filter y,$(CONFIG_NOVUS_FILEIO_SELFTEST)),1,0) \
          -DNOVUS_HTTPS_E2E_PROBE=$(E2E) \
          -DNOVUS_HDA_SELFTEST=$(if $(filter 1,$(HDA)),1,0) \
          -DNOVUS_PAT_LATE=$(if $(filter 0,$(PATLATE)),0,1) \
          $(if $(filter 1,$(E2E)),-DTLS13_KERN_DEBUG=1,)

# Public key only; the signing seed is never part of the build or image.
ifneq ($(strip $(NOVU_RELEASE_PUBKEY)),)
ifneq ($(shell printf '%s' '$(NOVU_RELEASE_PUBKEY)' | LC_ALL=C grep -Ec '^[0-9a-fA-F]{64}$$'),1)
$(error NOVU_RELEASE_PUBKEY must be 64 hexadecimal digits)
endif
CFLAGS += -DNOVU_RELEASE_PUBKEY=\"$(NOVU_RELEASE_PUBKEY)\"
endif
export NOVU_RELEASE_PUBKEY

# Link as a PE32+ EFI application: subsystem 10 = EFI application,
# image entry point is efi_main.
# --no-insert-timestamp keeps the PE/COFF header timestamp at zero, so a
# rebuild of the same sources produces byte-identical images.
LDFLAGS := -shared -nostdlib -Wl,-dll -Wl,--subsystem,10 -Wl,-e,efi_main \
           -Wl,--strip-debug -Wl,--no-insert-timestamp \
           -Wl,-Map=build/novus.map

# Flat object naming: path separators become underscores, e.g.
#   arch/x86_64/boot/main.c -> build/arch_x86_64_boot_main.o
# Every pinned source must map to a unique object name (true for the M1
# list: no two entries collapse onto the same build/xxx.o; the explicit
# per-file rules below never need the reverse mapping).
OBJS := $(foreach src,$(SRC) $(ASM_SRC),build/$(subst /,_,$(basename $(src))).o)

# make does not track changes to a rule's command line or CFLAGS, so switching
# E2E=0 <-> E2E=1 would otherwise silently reuse objects compiled with the
# other flag set (e.g. a probe with no test anchor, or production objects with
# E2E-only symbols). Record the full flag string in a stamp whose mtime only
# changes when the flags change, and make every object depend on it.
#
# The comparison runs on `cat` and `[` only. It used to call `cmp`, which is
# diffutils - not part of a base MSYS2 install. Where `cmp` is missing the
# `if !` is taken every single time, so this stamp is rewritten on every parse
# and every object in the tree looks stale: a one-line edit then rebuilds the
# whole kernel, and (before the same fix in the apps rule) relinks all
# seventeen Rust binaries with fat LTO. A build must not depend on a tool the
# documented toolchain does not install.
CFLAGS_STAMP := build/.cflags
$(shell mkdir -p build && \
  printf '%s\n' '$(CFLAGS)' > build/.cflags.tmp && \
  if [ -f $(CFLAGS_STAMP) ] && \
     [ "$$(cat $(CFLAGS_STAMP))" = "$$(cat build/.cflags.tmp)" ]; then \
    rm -f build/.cflags.tmp; \
  else \
    mv build/.cflags.tmp $(CFLAGS_STAMP); \
  fi)

# ---------------------------------------------------------------------------
# Rust static library (lib/novuslib-rs)
# ---------------------------------------------------------------------------
# Built by cargo for the x86_64-pc-windows-msvc target: that target emits
# COFF objects, which the mingw PE linker consumes directly. The ELF
# objects produced for x86_64-unknown-none cannot be linked into a PE
# image, so the msvc target is used even with a mingw toolchain.
RUST_DIR := lib/novuslib-rs
RUST_TARGET := x86_64-pc-windows-msvc
CARGO_TARGET_DIR := build/rust
# Cargo names staticlib output "novuslib_rs.lib" for msvc targets (no lib*.a
# prefix scheme); it is a plain COFF ar archive that mingw ld consumes.
RUST_LIB := $(CARGO_TARGET_DIR)/x86_64-pc-windows-msvc/release/novuslib_rs.lib

# Parse-time notice only (so 'make clean' and friends do not abort); the
# rule below fails with install guidance when the library is needed but
# cargo is genuinely missing.
CARGO := $(shell command -v cargo 2>/dev/null)
ifeq ($(CARGO),)
ifneq ($(wildcard $(HOME)/.cargo/bin/cargo),)
CARGO := $(HOME)/.cargo/bin/cargo
endif
endif
ifeq ($(CARGO),)
$(warning cargo not found in PATH -- $(RUST_LIB) cannot be rebuilt. Install Rust: curl https://sh.rustup.rs | sh -s -- -y && rustup target add x86_64-pc-windows-msvc)
endif

# Prerequisites: every file under RUST_DIR (excluding a local target/).
# find(1) instead of $(wildcard) so a not-yet-populated RUST_DIR yields an
# empty prerequisite list (expected while sources land) instead of a fatal
# "No rule to make target".
RUST_DEPS := $(shell find $(RUST_DIR) -type f -not -path '$(RUST_DIR)/target/*' 2>/dev/null | sort)

# ---------------------------------------------------------------------------
# 16-bit AP trampoline and its embedded binary blob
# ---------------------------------------------------------------------------
# ap_trampoline.S runs in 16-bit real mode on the AP core before paging is
# enabled, so it is assembled with dedicated flags: -m16 (none of the
# 64-bit -mcmodel/-fshort-wchar knobs) and no unwind tables / stack
# protector. The object is stripped to a flat binary and embedded into the
# image via a generated .incbin blob bracketed by the global symbols
# ap_trampoline_bin / ap_trampoline_bin_end.
TRAMPOLINE_SRC := arch/x86_64/kernel/ap_trampoline.S
TRAMPOLINE_OBJ := build/ap_trampoline.o
TRAMPOLINE_BIN := build/ap_trampoline.bin
TRAMP_BLOB_S := build/tramp_blob.S
TRAMP_BLOB_OBJ := build/tramp_blob.o

# ---------------------------------------------------------------------------
# Rules
# ---------------------------------------------------------------------------
.PHONY: all core server debug run clean banner

ifeq ($(ARCH),arm64)
# ARCH=arm64 / riscv64 / loongarch make the default goal build the selected
# port baseline, not the x86_64 image (whose kernel core is arch-specific).
all: arm64-efi
else ifeq ($(ARCH),riscv64)
all: riscv64-efi
else ifeq ($(ARCH),loongarch)
all: loongarch-efi
else
all: banner out/NOVUS.EFI
endif

# Diagnostic image: verbose console plus crash dumps on DEBUG_FAT32.
debug:
	$(MAKE) DEBUG=1 all

# Bootable core image: keep arch/kernel/fs/security and drop the optional
# user-facing layers. The switches are passed to a sub-make so every derived
# object and generated header uses the same configuration.
core:
	$(MAKE) ENABLE_graphics=0 ENABLE_wm=0 ENABLE_apps=0 ENABLE_win32=0 ENABLE_novusd=0 all

# Server edition: no graphics stack, text-only init on the serial console,
# serial install. Builds out/novus-server.iso.
server:
	$(MAKE) SERVER=1 all server-iso

# ---------------------------------------------------------------------------
# 一站式编译/打包入口：所有编译方法都从 make 目标可达（make help 查看）。
# ---------------------------------------------------------------------------
.PHONY: help run-server phone-fastboot phone-recovery phone-all \
        phonekit-selftest ci-host all-editions

NOVUS_VER := $(shell grep -m1 '^NOVUS_VERSION=' VERSION | cut -d= -f2)
PHONE_PROFILE ?= generic
PHONE_NAME ?= novus
PHONE_VERSION ?= $(NOVUS_VER)
PHONE_OUT ?= out/phone
PHONE_KERNEL ?= $(ARM64_OUT)/NOVUS-ARM64.EFI
PHONE_SYSTEM ?= out/novus.img

help:
	@echo "Novus OS 编译方法一览（全部从 make 可达）："
	@echo "  make all              桌面版：out/NOVUS.EFI + out/novus.img"
	@echo "  make iso              可刻录安装 ISO（live + 图形安装器）"
	@echo "  make server           服务器版（纯文本控制台）: out/novus-server.iso"
	@echo "  make run              QEMU 运行桌面版（等价 scripts/run.sh）"
	@echo "  make run-server       QEMU 运行服务器版（等价 make SERVER=1 run）"
	@echo "  make core             精简核心镜像（无图形栈/应用）"
	@echo "  make arm64 / riscv64 / loongarch        各架构移植基线"
	@echo "  make arm64-iso / arm64-server-iso / riscv64-iso / loongarch-iso"
	@echo "  make phone-fastboot   手机线刷包（fastboot zip）到 $(PHONE_OUT)/"
	@echo "  make phone-recovery   手机卡刷包（recovery zip）到 $(PHONE_OUT)/"
	@echo "  make phone-all        线刷包 + 卡刷包一次生成"
	@echo "  make phonekit-selftest phonekit 打包工具自检（122 项）"
	@echo "  make smoke / precheck / ci-host          回归测试"
	@echo "  make all-editions     桌面版 + 服务器版依次构建"
	@echo "  手机包变量：PHONE_PROFILE=$(PHONE_PROFILE) PHONE_NAME=$(PHONE_NAME)"
	@echo "    PHONE_VERSION=$(PHONE_VERSION) PHONE_KERNEL=$(PHONE_KERNEL) PHONE_SYSTEM=$(PHONE_SYSTEM)"

run-server:
	$(MAKE) SERVER=1 run

# 手机安装介质打包前置检查：ARM64 内核与系统镜像必须存在。
phone-deps:
	@test -f "$(PHONE_KERNEL)" || { echo "[FAIL] 缺少 ARM64 内核 $(PHONE_KERNEL)：先 make arm64（需要 aarch64 工具链）" >&2; exit 1; }
	@test -f "$(PHONE_SYSTEM)" || { echo "[FAIL] 缺少系统镜像 $(PHONE_SYSTEM)：先 make all" >&2; exit 1; }

# 线刷包：images/*.img + flash_all.sh/.bat + SHA256SUMS + manifest.json
phone-fastboot: arm64 phone-deps
	python3 tools/phonekit/phonekit.py build --profile $(PHONE_PROFILE) \
	    --name $(PHONE_NAME) --version $(PHONE_VERSION) --no-recovery \
	    --kernel $(PHONE_KERNEL) --image system=$(PHONE_SYSTEM) \
	    --output-dir $(PHONE_OUT)
	@echo "[OK] 线刷包: $(PHONE_OUT)/novus-$(PHONE_PROFILE)-$(PHONE_VERSION)-fastboot.zip"

# 卡刷包：META-INF/update-binary + payload/*.img（第三方 recovery 刷入）
phone-recovery: arm64 phone-deps
	python3 tools/phonekit/phonekit.py build --profile $(PHONE_PROFILE) \
	    --name $(PHONE_NAME) --version $(PHONE_VERSION) --no-fastboot \
	    --kernel $(PHONE_KERNEL) --image system=$(PHONE_SYSTEM) \
	    --output-dir $(PHONE_OUT)
	@echo "[OK] 卡刷包: $(PHONE_OUT)/novus-$(PHONE_PROFILE)-$(PHONE_VERSION)-recovery.zip"

phone-all: arm64 phone-deps
	python3 tools/phonekit/phonekit.py build --profile $(PHONE_PROFILE) \
	    --name $(PHONE_NAME) --version $(PHONE_VERSION) \
	    --kernel $(PHONE_KERNEL) --image system=$(PHONE_SYSTEM) \
	    --output-dir $(PHONE_OUT)
	@echo "[OK] 线刷包+卡刷包: $(PHONE_OUT)/"

phonekit-selftest:
	bash scripts/phonekit-selftest.sh

# 宿主机全套回归（phonekit / shell-exec / svc-abi / 驱动布局等）
ci-host:
	python3 scripts/ci_host.py

# 桌面版与服务器版依次构建（共用 build/ 目录，不能并行）
all-editions: all
	$(MAKE) SERVER=1 all server-iso

# Configuration summary printed before anything is built.
banner:
	@echo "Novus OS build: arch=$(CONFIG_NOVUS_ARCH) min_mem=$(CONFIG_NOVUS_MIN_MEMORY_MB)MB smp=$(CONFIG_NOVUS_SMP) a_core_disable=$(CONFIG_NOVUS_A_CORE_DISABLE) novusfs=$(CONFIG_NOVUS_NOVUSFS) wal=$(CONFIG_NOVUS_WAL) merkle=$(CONFIG_NOVUS_MERKLE) nkm=$(CONFIG_NOVUS_NKM) installer=$(CONFIG_NOVUS_INSTALLER) display=$(NOVUS_CFG_DISPLAY) gui=$(NOVUS_CFG_GUI) ipc=$(CONFIG_NOVUS_IPC) wm=$(NOVUS_CFG_WM) cppcc=$(CONFIG_USER_CPPCC) win32=$(NOVUS_CFG_WIN32) apps=$(NOVUS_CFG_APPS) novusd=$(NOVUS_CFG_NOVUSD)"

# ---------------------------------------------------------------------------
# Wallpaper photos (assets/backgrounds)
# ---------------------------------------------------------------------------
# The photos do NOT go into the EFI image. They are packed into one file,
# WALLPAPERS.PKG, by tools/wpkg (see tools/tools.mk); the boot stage reads
# that file off the ESP into reserved pages before ExitBootServices and the
# kernel's wallpaper layer indexes into those pages. Keeping ~3.7 MB of JPEG
# out of the loader is what lets the live ESP stay under the 32 MB ceiling of
# the El Torito boot entry, and a medium without the file still boots - the
# desktop then paints a flat colour instead of a photo.
#
# The source photos are 6000..8640 px wide; what gets packed is
# assets/backgrounds-screen, resampled to 2560 px on the long edge, which is
# what the package budget allows (see tools/wpgen/wpgen.py for the numbers).
# The order here is the wallpaper index order: index 0 is the default and
# must match graphics/nd_wallpaper.c and the theme's paper colours. Defined
# after the 'all' target on purpose: make takes the first target it sees as
# the default.
WP_DIR    := assets/backgrounds-screen
WP_IMGS := $(WP_DIR)/novus-paper-polar.jpg \
           $(WP_DIR)/novus-paper-ring.jpg \
           $(WP_DIR)/novus-paper-strata.jpg \
           $(WP_DIR)/novus-paper-lattice.jpg \
           $(WP_DIR)/novus-paper-daylight.jpg \
           $(WP_DIR)/pexels-codioful-6985184.jpg \
           $(WP_DIR)/pexels-ian-panelo-40321675.jpg \
           $(WP_DIR)/mrbinz-vietnam-10445204_1920.jpg \
           $(WP_DIR)/pexels-thales13-40360883.jpg \
           $(WP_DIR)/pexels-tu-n-vu-2153773491-40278712.jpg \
           $(WP_DIR)/treptoweralex-usa-9889580.jpg \
           $(WP_DIR)/pexels-snapsbyclark-12981877.jpg

# Cross-layer glyph inputs are explicit, one entry per owning module, so a
# disabled module never leaves a dangling prerequisite and no wildcard can
# silently pull another layer into the font generator.
FONT_UI_SOURCES := $(if $(filter 1,$(ENABLE_graphics)),$(wildcard graphics/*.c)) \
                   $(if $(filter 1,$(ENABLE_kernel)),$(wildcard kernel/*.c)) \
                   $(if $(filter 1,$(ENABLE_wm)),$(wildcard wm/novus-wm/*.c)) \
                   $(if $(filter 1,$(ENABLE_apps)),$(shell find apps/src -name '*.rs' -type f))
build/nd_font_fallback.h: tools/fontgen/fallback.py graphics/nd_font_data.bin $(FONT_UI_SOURCES) | build
	python3 tools/fontgen/fallback.py $@

ifeq ($(ENABLE_graphics),1)
build/graphics_nd_font.o: build/nd_font_fallback.h
endif

# ---------------------------------------------------------------------------
# Shell icons (assets/icons)
# ---------------------------------------------------------------------------
# The SVG sources are rendered to ICO by tools/icons/mkico.py on the host and
# committed; the Makefile only needs to turn those ICO files into C blobs so
# the decoder in graphics/nd_icon.c has a built-in set on a medium with no
# system partition. A matching file in /Novus/icons/<name>.ico still wins at
# runtime - see graphics/nd_icon.h. On hosts without librsvg (e.g. WSL),
# python3 tools/icons/draw_color_icons.py regenerates the same multi-colour
# set directly with PIL.
ICON_DIR  := assets/icons
ICON_IMGS := $(sort $(wildcard $(ICON_DIR)/*.ico))
ICON_BLOB_H := build/icons_blobs.h

$(ICON_BLOB_H): $(ICON_IMGS) | build
	@{ \
	echo '/* generated from assets/icons by the Makefile - do not edit */'; \
	echo '#ifndef NOVUS_ICONS_BLOBS_H'; \
	echo '#define NOVUS_ICONS_BLOBS_H'; \
	for f in $(ICON_IMGS); do \
	n=`basename $$f .ico`; \
	c=`echo $$n | tr '-' '_'`; \
	echo '/* '"$$n"'.ico */'; \
	python3 tools/gen_cblob.py k_ico_$$c $$f; \
	done; \
	echo 'typedef struct {'; \
	echo '  const char        *name;'; \
	echo '  const unsigned char *data;'; \
	echo '  unsigned int       len;'; \
	echo '} nd_icon_blob_row_t;'; \
	echo 'static const nd_icon_blob_row_t g_icon_blob_rows[] = {'; \
	for f in $(ICON_IMGS); do \
	n=`basename $$f .ico`; \
	c=`echo $$n | tr '-' '_'`; \
	echo '  {"'"$$n"'", k_ico_'"$$c"', (unsigned int)sizeof(k_ico_'"$$c"')},'; \
	done; \
	echo '};'; \
	echo '#define ND_ICON_BLOB_COUNT (sizeof(g_icon_blob_rows) / sizeof(g_icon_blob_rows[0]))'; \
	echo '#endif'; \
	} > $@

ifeq ($(ENABLE_graphics),1)
build/graphics_nd_icon.o: $(ICON_BLOB_H)
endif

# VGA text-mode character generator (8x16 ASCII) for the pure-text server
# console: baked into a C array that drivers/gpu/drm/vga.c loads into plane 2.
VGA_FONT_BIN := assets/vga_font_8x16.bin
VGA_FONT_H   := build/vga_font.h
$(VGA_FONT_H): $(VGA_FONT_BIN) tools/gen_cblob.py | build
	python3 tools/gen_cblob.py k_vga_font $(VGA_FONT_BIN) > $@
build/drivers_gpu_drm_vga.o: $(VGA_FONT_H)

# Boot logo: the splash runs before the heap and before any image decoder, so
# boot.png is baked into a plain ARGB blob that nd_boot.c can blit directly.
BOOT_LOGO_PNG := assets/splash/boot.png
BOOT_LOGO_H   := build/boot_logo.h

$(BOOT_LOGO_H): $(BOOT_LOGO_PNG) tools/splash/mkbootlogo.py | build
	python3 tools/splash/mkbootlogo.py $@

ifeq ($(ENABLE_graphics),1)
build/graphics_nd_boot.o: $(BOOT_LOGO_H)
endif

# EDK II splash: keep the PNG alpha channel for the standalone GOP app. This
# header is an input to the EDK II build, not to the normal kernel build, so
# it is generated on demand rather than pulled into $(OBJS).
EFI_LOGO_H    := edk2/NovusSplash/LogoPixels.h
EFI_SPINNER_H := edk2/NovusSplash/SpinnerFrames.h

.PHONY: efi-logo efi-spinner
efi-logo: $(EFI_LOGO_H)
efi-spinner: $(EFI_SPINNER_H)

$(EFI_LOGO_H): $(BOOT_LOGO_PNG) tools/splash/mkefilogo.py
	python3 tools/splash/mkefilogo.py $@

$(EFI_SPINNER_H): tools/splash/mkspinner.py
	python3 tools/splash/mkspinner.py $@

# Link the final EFI image. Static archives go after the plain objects so
# the linker extracts members on demand; the tramp_blob object carries the
# embedded trampoline binary.
out/NOVUS.EFI: $(OBJS) $(TRAMP_BLOB_OBJ) $(RUST_LIB) | out
	$(CC) $(LDFLAGS) $(OBJS) $(TRAMP_BLOB_OBJ) $(RUST_LIB) -o $@

# Build the Rust static library with cargo (see the section above for why
# the msvc target). CARGO_TARGET_DIR is passed as an absolute path because
# the recipe cd's into RUST_DIR first.
$(RUST_LIB): $(RUST_DEPS)
	@test -n "$(CARGO)" || { \
	echo "ERROR: cargo not found in PATH; cannot build $(RUST_LIB)." >&2; \
	echo "Install Rust: curl https://sh.rustup.rs | sh -s -- -y && rustup target add x86_64-pc-windows-msvc" >&2; \
	exit 1; }
	@test -f $(RUST_DIR)/Cargo.toml || { \
	echo "ERROR: $(RUST_DIR)/Cargo.toml not found; cannot build $(RUST_LIB)." >&2; \
	exit 1; }
	cd $(RUST_DIR) && CARGO_TARGET_DIR=$(CURDIR)/$(CARGO_TARGET_DIR) $(CARGO) build --release --target $(RUST_TARGET)

# ---------------------------------------------------------------------------
# M8 application images: Rust -> flat blob -> embedded C array
# ---------------------------------------------------------------------------
# The three system applications are ordinary Rust programs built for
# x86_64-unknown-none with apps/link.ld, which places _start at 0x400000
# and emits one flat image per app. objcopy drops the ELF wrapper,
# nuc_spawn_blob() maps the result at the same address, and the
# generated header turns each blob into a C array the kernel links
# (kernel/apps.c is the table).
APPS_DIR    := apps
APPS_TARGET := $(CURDIR)/build/rust-apps
APPS_STAMP  := build/apps.stamp
APPS_NAMES  := fileman taskman settings netman session setup nsh devmgmt novusd dwm hello calc notepad paint charmap fontview clock perfmon eventvwr resmon services regedit diskmgmt cleandisk cmd control winver taskbar imgview player nuspython oobe browser help sortviz pomodoro age morse wordcount loan counter todo bmi epoch percent prime roman hexdump random tetris tictactoe life snake display timer base64tool hashtool minesweeper game2048 colorpick worldclock calendar dxdiag unitconv stopwatch pdfview
APPS_NAMES  := $(if $(filter 1,$(ENABLE_apps)),$(filter-out $(if $(filter 0,$(ENABLE_novusd)),novusd),$(APPS_NAMES)))
# The server edition ships the text shell only: no GUI applications.
ifeq ($(SERVER),1)
APPS_NAMES  := nsh
endif
APPS_BINS   := $(addprefix out/apps/,$(addsuffix .bin,$(APPS_NAMES)))
APPS_BLOB_H := build/apps_blobs.h
APPS_DEPS   := $(shell find $(APPS_DIR)/src -type f 2>/dev/null | sort) \
               security/novu/carrier.rs VERSION components.toml assets/terms.toml \
               $(APPS_DIR)/Cargo.toml $(APPS_DIR)/link.ld \
               $(APPS_DIR)/.cargo/config.toml $(APPS_DIR)/build.rs \
               $(APPS_DIR)/imgview_jpeg.c $(APPS_DIR)/imgview_gif.c \
               $(APPS_DIR)/imgview_png.c $(APPS_DIR)/imgview_bmp.c \
               $(APPS_DIR)/imgview_pnm.c $(APPS_DIR)/imgview_tga.c \
               $(APPS_DIR)/imgview_qoi.c $(APPS_DIR)/imgview_ico.c \
               $(APPS_DIR)/imgview_avi.c \
               $(APPS_DIR)/player_codecs.c \
               $(APPS_DIR)/third_party/minimp3.h \
               $(APPS_DIR)/third_party/dr_flac.h \
               $(APPS_DIR)/third_party/compat/stdlib.h \
               $(APPS_DIR)/third_party/compat/string.h \
               graphics/nd_jpeg.c graphics/nd_jpeg.h \
               graphics/nd.h kernel/kernel.h kernel/heap.h arch/x86_64/include/uefi.h

# NovusDefender is a separate no_std workspace so its host tests and C core
# stay isolated from the shell crate; only the final flat binary is embedded.
NOVUSD_DIR    := user/novusd
NOVUSD_TARGET := $(CURDIR)/build/rust-novusd
NOVUSD_STAMP  := build/novusd.stamp
NOVUSD_DEPS   := $(shell find $(NOVUSD_DIR)/c $(NOVUSD_DIR)/rust -type f \
                   \( -name '*.rs' -o -name '*.c' -o -name '*.h' \
                      -o -name '*.toml' -o -name '*.ld' \) \
                   -not -path '*/target/*' 2>/dev/null | sort) \
                 $(NOVUSD_DIR)/Cargo.toml $(NOVUSD_DIR)/Cargo.lock \
                 $(NOVUSD_DIR)/link.ld \
                 $(NOVUSD_DIR)/rust/nd-platform-novus/.cargo/config.toml

# Rust consumes the release key, file I/O feature and optional build ID.
# Depending on $(CFLAGS_STAMP) instead made every
# unrelated Kconfig or E2E switch stale the stamp, and a stale stamp costs a full
# fat-LTO rebuild of all seventeen app binaries (`-C lto -C codegen-units=1`
# each) - hours on a loaded desktop for a change that cannot reach the Rust
# code. Track only what the Rust build actually consumes.
APPS_CFG_STAMP := build/.apps-cfg
$(shell mkdir -p build && \
  printf '%s|%s|%s\n' '$(NOVU_RELEASE_PUBKEY)' '$(CONFIG_NOVUS_FILEIO_SELFTEST)' "$$NOVUS_BUILD_REVISION" > build/.apps-cfg.tmp && \
  if [ -f $(APPS_CFG_STAMP) ] && \
     [ "$$(cat $(APPS_CFG_STAMP))" = "$$(cat build/.apps-cfg.tmp)" ]; then \
    rm -f build/.apps-cfg.tmp; \
  else \
    mv build/.apps-cfg.tmp $(APPS_CFG_STAMP); \
  fi)

$(APPS_STAMP): $(APPS_DEPS) $(APPS_CFG_STAMP) | build
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found in PATH." >&2; exit 1; }
	cd $(APPS_DIR) && CARGO_TARGET_DIR=$(APPS_TARGET) $(CARGO) build --release \
	--target x86_64-unknown-none $(if $(filter y,$(CONFIG_NOVUS_FILEIO_SELFTEST)),--features fileio-selftest,)
	@touch $@

out/apps/%.bin: $(APPS_STAMP) | out
	@mkdir -p out/apps
	$(OBJCOPY) -O binary $(APPS_TARGET)/x86_64-unknown-none/release/$* $@
	@printf 'apps: %s %s bytes\n' $* "$$(wc -c < $@)"

$(NOVUSD_STAMP): $(NOVUSD_DEPS) $(if $(filter 1,$(ENABLE_apps)),$(APPS_STAMP)) | build
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found in PATH." >&2; exit 1; }
	cd $(NOVUSD_DIR)/rust/nd-platform-novus && \
	CARGO_TARGET_DIR=$(NOVUSD_TARGET) $(CARGO) build --release --features app
	@touch $@

out/apps/novusd.bin: $(NOVUSD_STAMP) | out
	@mkdir -p out/apps
	$(OBJCOPY) -O binary $(NOVUSD_TARGET)/x86_64-unknown-none/release/novusd $@
	@printf 'apps: novusd %s bytes\n' "$$(wc -c < $@)"
	@test "$$(wc -c < $@)" -le 131072 || { echo 'novusd image exceeds 128 KiB' >&2; exit 1; }

$(APPS_BLOB_H): $(APPS_BINS) Makefile tools/gen_cblob.py | build
	@set -e; trap 'rm -f "$@.tmp"' EXIT; \
	{ echo '/* Generated by the build: M8 application blobs. */'; \
	echo '#ifndef NOVUS_APPS_BLOBS_H'; \
	echo '#define NOVUS_APPS_BLOBS_H'; \
	for n in $(APPS_NAMES); do \
		target="$(APPS_TARGET)"; \
		if [ "$$n" = novusd ]; then target="$(NOVUSD_TARGET)"; fi; \
		elf="$$target/x86_64-unknown-none/release/$$n"; \
		test -s "$$elf" || { echo "Missing application ELF: $$n" >&2; exit 1; }; \
		python3 tools/gen_cblob.py k_app_$$n out/apps/$$n.bin "$$elf"; \
		echo '#define NOVUS_APP_'$$n' 1'; \
	done; \
	echo '#endif'; } > "$@.tmp"; \
	mv "$@.tmp" "$@"

# ---------------------------------------------------------------------------
# M9 Win32 compatibility sample: mingw PE32+ -> embedded C array
# ---------------------------------------------------------------------------
# The sample is a real Windows x64 executable (no CRT, explicit entry), so
# the kernel's PE loader has a genuine import table and relocation table to
# process. It is linked at 0x400000 while the kernel maps it at 0x50000000,
# which forces the base relocation path that M9 exists to exercise.
WIN32_BINS   := out/win32/hello.exe out/win32/window.exe out/win32/tlsdemo.exe out/win32/msgdemo.exe out/win32/fileio.exe out/win32/wsdemo.exe out/win32/ctrldemo.exe out/win32/menudemo.exe out/win32/cpp98test.exe out/win32/resdemo.exe out/win32/editdemo.exe out/win32/verdemo.exe out/win32/crtsample.exe out/win32/dlltest.exe out/win32/compatdemo.exe out/win32/wpsdemo.exe
WIN32_BINS   := $(if $(filter 1,$(ENABLE_win32)),$(WIN32_BINS))
# A real PE32+ DLL written to the simulated C: volume by dlltest.exe, and the
# generated byte array that dlltest carries so no rootfs seed is required.
WIN32_DLL    := out/win32/sampledll.dll
WIN32_DLL_H  := build/win32_dll_blob.h
# Not compilable here: this toolchain has no 32-bit target, and a .COM is
# 16-bit real mode rather than a container. Both are written byte for byte by
# tools/mkpe32.py so the loader's refusal path has real inputs.
WIN32_GEN    := out/win32/hello32.exe out/win32/dosdemo.com
# A genuine 32-bit PE built by the mingw i686 target. Unlike hello32.exe,
# wowdemo32.exe is meant to run: it exercises CS.L=0, int 0x80 and stdcall.
WOW32_CC     := i686-w64-mingw32-gcc
WOW32_DEMO   := out/win32/wowdemo32.exe
WIN32_BLOB_H := build/win32_blobs.h

# hello.exe proves the console and memory calls; window.exe proves the
# user32 path (class, window, message loop, paint). Both are linked at
# 0x400000 while the kernel maps them at 0x50000000, which forces the
# base relocation path M9 exists to exercise.
out/win32/%.exe: user/win32compat/samples/%.c | out
	@mkdir -p $(@D)
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-stack-arg-probe \
	-nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $< -lkernel32 -ladvapi32 -luser32 -lgdi32 -lws2_32

# Default MinGW CRT sample: NOT -nostdlib. It enters mainCRTStartup and links
# msvcrt.dll, proving the loader/API table handle a normal cross-compiled
# console program (__getmainargs, __initenv, _commode, printf family, malloc).
out/win32/crtsample.exe: user/win32compat/samples/crtsample.c | out
	@mkdir -p $(@D)
	$(CC) -O2 -Wall -Wextra -s -Wl,--no-insert-timestamp -o $@ $<

# On-disk DLL sample: no CRT imports, real export directory and relocations.
$(WIN32_DLL): user/win32compat/samples/sampledll.c | out
	@mkdir -p $(@D)
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -nostdlib -nostartfiles -shared \
	-Wl,--image-base,0x180000000 -Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,--entry,DllMain -o $@ $<

$(WIN32_DLL_H): $(WIN32_DLL) | build
	python3 tools/gen_cblob.py k_sampledll_dll $(WIN32_DLL) > $@

out/win32/dlltest.exe: user/win32compat/samples/dlltest.c $(WIN32_DLL_H) | out
	@mkdir -p $(@D)
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-stack-arg-probe \
	-nostdlib -nostartfiles -Ibuild \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $< -lkernel32

# Self-hosted C++98 sample: the G++ frontend compiles the unmodified test
# against the project's own standard library headers (no libstdc++, no CRT),
# and the whole thing links -nostdlib against the seven kernel32 APIs the
# compatibility layer already provides. Only SetConsoleTextAttribute is new.
CPP98_INC   := user/win32compat/include
CPP98_FLAGS := -std=c++98 -nostdinc++ -I$(CPP98_INC) -fno-exceptions -fno-rtti \
               -fno-threadsafe-statics -fno-stack-protector -fno-builtin \
               -fno-asynchronous-unwind-tables -O1
CPP98_SRC   := user/win32compat/samples/C++98_head_compilation_test.cpp
out/win32/cpp98test.exe: $(CPP98_SRC) $(CPP98_INC)/novus_entry.cpp | out
	@mkdir -p $(@D)
	$(CXX) $(CPP98_FLAGS) -c $(CPP98_SRC) -o $(@D)/cpp98test.o
	$(CXX) $(CPP98_FLAGS) -c $(CPP98_INC)/novus_entry.cpp -o $(@D)/cpp98test_entry.o
	$(CXX) -nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $(@D)/cpp98test.o $(@D)/cpp98test_entry.o -lkernel32

# resdemo.exe carries a .rsrc section: windres turns the .rc into a COFF
# object and the linker puts it in the image, which is how a Windows program
# gets its strings and menus out of itself.
out/win32/resdemo.res.o: user/win32compat/samples/resdemo.rc | out
	$(WINDRES) -I user/win32compat/samples -i $< -o $@

out/win32/compatdemo.exe: user/win32compat/samples/compatdemo.c | out
	@mkdir -p $(@D)
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-stack-arg-probe \
	-nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $< -lkernel32 -ladvapi32 -luser32 -lgdi32 -lws2_32 \
	-lshell32 -lshlwapi

# WPS Office compatibility self-test: Unicode window/message/GDI path plus
# locale, shell folders, COM, IMM32, uxtheme, DWM and winmm.
out/win32/wpsdemo.exe: user/win32compat/samples/wpsdemo.c | out
	@mkdir -p $(@D)
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-stack-arg-probe \
	-nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $< -lkernel32 -ladvapi32 -luser32 -lgdi32 -lws2_32 \
	-lshell32 -lole32 -limm32 -luxtheme -ldwmapi -lwinmm

out/win32/resdemo.exe: user/win32compat/samples/resdemo.c out/win32/resdemo.res.o | out
	$(CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -mno-stack-arg-probe \
	-nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--dynamicbase -Wl,--enable-reloc-section \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,novus_win32_main \
	-o $@ $< out/win32/resdemo.res.o \
	-lkernel32 -ladvapi32 -luser32 -lgdi32 -lws2_32

# Two images that exist to be recognised and refused rather than run:
# a PE32 (32-bit) image and a raw 16-bit .COM. Written by the script because
# no 32-bit compiler is installed here.
$(WIN32_GEN): tools/mkpe32.py | out
	@mkdir -p out/win32
	python3 tools/mkpe32.py out/win32

$(WOW32_DEMO): user/win32compat/samples/wowdemo32.c | out
	@test -n "$$(command -v $(WOW32_CC))" || { \
	echo "ERROR: $(WOW32_CC) not found; cannot build the WOW32 demo." >&2; \
	exit 1; }
	@mkdir -p $(@D)
	$(WOW32_CC) -O2 -ffreestanding -fno-stack-protector \
	-fno-asynchronous-unwind-tables -nostdlib -nostartfiles \
	-Wl,--subsystem,console -Wl,--image-base,0x400000 \
	-Wl,--disable-auto-import -Wl,--no-insert-timestamp \
	-Wl,-e,__start \
	-o $@ $< -lkernel32

$(WIN32_BLOB_H): $(WIN32_BINS) $(WIN32_GEN) $(WOW32_DEMO) | build
	@{ echo '/* Generated by the build: M9 Win32 sample images. */'; \
	echo '#ifndef NOVUS_WIN32_BLOBS_H'; \
	echo '#define NOVUS_WIN32_BLOBS_H'; \
	python3 tools/gen_cblob.py k_app_hello_exe out/win32/hello.exe; \
	python3 tools/gen_cblob.py k_app_window_exe out/win32/window.exe; \
	python3 tools/gen_cblob.py k_app_tlsdemo_exe out/win32/tlsdemo.exe; \
	python3 tools/gen_cblob.py k_app_msgdemo_exe out/win32/msgdemo.exe; \
	python3 tools/gen_cblob.py k_app_fileio_exe out/win32/fileio.exe; \
	python3 tools/gen_cblob.py k_app_wsdemo_exe out/win32/wsdemo.exe; \
	python3 tools/gen_cblob.py k_app_ctrldemo_exe out/win32/ctrldemo.exe; \
	python3 tools/gen_cblob.py k_app_menudemo_exe out/win32/menudemo.exe; \
	python3 tools/gen_cblob.py k_app_resdemo_exe out/win32/resdemo.exe; \
	python3 tools/gen_cblob.py k_app_editdemo_exe out/win32/editdemo.exe; \
	python3 tools/gen_cblob.py k_app_verdemo_exe out/win32/verdemo.exe; \
	python3 tools/gen_cblob.py k_app_compatdemo_exe out/win32/compatdemo.exe; \
	python3 tools/gen_cblob.py k_app_wpsdemo_exe out/win32/wpsdemo.exe; \
	python3 tools/gen_cblob.py k_app_cpp98test_exe out/win32/cpp98test.exe; \
	python3 tools/gen_cblob.py k_app_crtsample_exe out/win32/crtsample.exe; \
	python3 tools/gen_cblob.py k_app_dlltest_exe out/win32/dlltest.exe; \
	python3 tools/gen_cblob.py k_app_hello32_exe out/win32/hello32.exe; \
	python3 tools/gen_cblob.py k_app_dosdemo_com out/win32/dosdemo.com; \
	python3 tools/gen_cblob.py k_app_wowdemo32_exe out/win32/wowdemo32.exe; \
	echo '#endif'; } > $@

# apps.c includes the generated headers; nothing else does.
build/kernel_apps.o: $(if $(filter 1,$(ENABLE_apps)),$(APPS_BLOB_H)) \
                     $(if $(filter 1,$(ENABLE_win32)),$(WIN32_BLOB_H))

# 16-bit AP trampoline: real-mode code, so dedicated flags (no -mcmodel,
# no -fshort-wchar, no unwind tables, no stack protector).
$(TRAMPOLINE_OBJ): $(TRAMPOLINE_SRC) | build
	$(CC) -m16 -ffreestanding -fno-asynchronous-unwind-tables -fno-stack-protector -c $< -o $@

# Flat binary of the trampoline (loaded as raw bytes by the BSP).
$(TRAMPOLINE_BIN): $(TRAMPOLINE_OBJ)
	$(OBJCOPY) -O binary $< $@

# Generated assembly embedding the trampoline binary via .incbin,
# bracketed by the global symbols ap_trampoline_bin / ap_trampoline_bin_end.
# The blob references the binary by the path make was invoked with, which
# keeps the line free of non-ASCII absolute paths (a UTF-8 path reaches the
# assembler mojibake'd on Windows hosts) and still resolves because the
# compiler runs with the project root as its working directory.
$(TRAMP_BLOB_S): $(TRAMPOLINE_BIN)
	@printf '\t.globl ap_trampoline_bin\nap_trampoline_bin:\n\t.incbin "%s"\n\t.globl ap_trampoline_bin_end\nap_trampoline_bin_end:\n' '$<' > $@

$(TRAMP_BLOB_OBJ): $(TRAMP_BLOB_S) | build
	$(CC) $(CFLAGS) -c $< -o $@

# The AP trampoline is arch-owned even though it is built from generated
# artifacts rather than an arch/ source path. Declare the cross-step edge
# explicitly so `make modules` covers every object the kernel image links.
ifeq ($(ENABLE_arch),1)
module-arch: $(TRAMPOLINE_OBJ) $(TRAMP_BLOB_OBJ)
endif

# Compile every C/asm source into a flat object under build/. One explicit
# rule per source is generated from $(SRC) and $(ASM_SRC) (a single pattern
# rule cannot portably reverse the flattened stem back to the real source
# path):
#   arch/x86_64/boot/main.c -> build/arch_x86_64_boot_main.o
define COMPILE_rule
build/$(subst /,_,$(basename $(1))).o: $(1) $(CFLAGS_STAMP) | build
	$$(CC) $$(CFLAGS) -c $$< -o $$@
endef
$(foreach src,$(SRC) $(ASM_SRC),$(eval $(call COMPILE_rule,$(src))))

# Header dependencies: -MMD writes a .d next to each object, and the
# include below makes a changed header rebuild its users. Without it a
# protocol or config header edit silently left stale objects behind -
# exactly the kind of bug that only shows up as "the kernel ignores my
# new limit".
-include $(OBJS:.o=.d)

# nkm.c embeds the generated test module array. Without this edge a
# regenerated module (make nkm-test-module) leaves the object untouched
# and the kernel keeps carrying a module image that exists nowhere else.
ifeq ($(ENABLE_security),1)
ifeq ($(CONFIG_NOVUS_NKM),y)
build/security_nkm_nkm.o: security/nkm/nkm_test_module.h
endif
endif

# Output directories.
out build:
	mkdir -p $@

# Build, then boot the image in QEMU.
# Regenerate the design tokens (graphics/nd_theme.[ch], apps/src/theme.rs).
# The generated files are committed, so a normal build needs no Python.
theme:
	python3 tools/themegen/themegen.py

run: all $(CPPCC_RUN_DEP) out/wallpapers.pkg
	@if [ "$(CONFIG_USER_CPPCC)" = "y" ]; then \
        mkdir -p esp; \
        cp out/cppcc/hello.nuc esp/DEMO.NUC; \
    fi
	scripts/run.sh "$(MEM)"

# Boot the testapp ISO: the disc exposes /media/cdrom0/testapp/*.exe to the
# shell, where `run /media/cdrom0/testapp/<name>.exe` starts a PE32 image
# through the WOW32 executor.
run-testapp: iso-testapp
	scripts/run-iso.sh "$(MEM)" "" out/novus-testapp.iso

# Remove all build artifacts.
clean:
	rm -rf build out esp

# ---------------------------------------------------------------------------
# ARM64 port baseline
# ---------------------------------------------------------------------------
# The ARM64 port is a work in progress: the UEFI surface, CPU primitives and
# the portable driver/UI subset already build for AArch64, while the kernel
# core is still x86_64 only (see docs/ARM64 移植说明.md). 'arm64-efi' (or
# 'make ARCH=arm64') produces the PE32+ UEFI application and the inspectable
# ELF with the exception vector table; 'check-portability' runs the same gate.
ARM64_OUT := build/arm64
RISCV64_OUT := build/riscv64
LOONGARCH_OUT := build/loongarch

ifeq ($(ARCH),arm64)
.DEFAULT_GOAL := arm64-efi
else ifeq ($(ARCH),riscv64)
.DEFAULT_GOAL := riscv64-efi
else ifeq ($(ARCH),loongarch)
.DEFAULT_GOAL := loongarch-efi
endif

.PHONY: arm64-efi arm64 arm64-desktop arm64-server check-portability \
        riscv64-efi riscv64 check-riscv64 \
        loongarch-efi loongarch check-loongarch loongarch-boot arm64-boot \
        arm64-iso arm64-server-iso riscv64-iso loongarch-iso check-port-iso

arm64-efi arm64:
	@mkdir -p $(ARM64_OUT)
	bash scripts/arm64-portability.sh

# Both editions are built by arm64-portability.sh; these aliases make the
# deliverable names explicit for scripts and documentation.
arm64-desktop arm64-server: arm64-efi

check-portability:
	bash scripts/arm64-portability.sh

# RISC-V 64-bit port baseline (RV64GC). lld-link has no /machine:riscv64,
# so this builds an ELF64 image with the vectored trap table instead of a
# PE32+ EFI application; see docs/RISC-V 移植说明.md.
riscv64-efi riscv64:
	@mkdir -p $(RISCV64_OUT)
	bash scripts/riscv64-portability.sh

check-riscv64:
	bash scripts/riscv64-portability.sh

# Port ISOs: the ESP carries this architecture's UEFI fallback path
# (BOOTAA64.EFI / BOOTRV64.ELF) inside a standard El Torito UEFI disc.
# These are UEFI bring-up/portability artifacts, not installable releases.
arm64-iso:
	bash scripts/port-iso.sh arm64
	PORT_ISO_SKIP_BUILD=1 bash scripts/port-iso.sh arm64-server
	python3 scripts/check_port_iso.py out/novus-arm64.iso arm64
	python3 scripts/check_port_iso.py out/novus-arm64-server.iso arm64-server

arm64-server-iso:
	PORT_ISO_SKIP_BUILD=1 bash scripts/port-iso.sh arm64-server
	python3 scripts/check_port_iso.py out/novus-arm64-server.iso arm64-server

riscv64-iso:
	bash scripts/port-iso.sh riscv64
	python3 scripts/check_port_iso.py out/novus-riscv64.iso riscv64

# LoongArch 64-bit port baseline (LA464). lld-link has no LoongArch machine
# type, so this builds an ELF64 image with the exception vector table
# instead of a PE32+ EFI application; see docs/LoongArch 移植说明.md.
loongarch-efi loongarch:
	@mkdir -p $(LOONGARCH_OUT)
	bash scripts/loongarch-portability.sh

check-loongarch:
	bash scripts/loongarch-portability.sh

# End-to-end proof under real firmware: loads the PE32+/LoongArch image in
# QEMU with EDK2 and checks that efi_main actually ran. Reports SKIP when
# qemu-system-loongarch64 or the firmware package is missing.
loongarch-boot:
	bash scripts/loongarch-boot-test.sh

# End-to-end proof for the ARM64 port: firmware loads the PE32+/ARM64 image
# and efi_main prints its report with correct line endings, a real memory
# figure and a success exit status.
arm64-boot:
	bash scripts/arm64-boot-test.sh

loongarch-iso:
	bash scripts/port-iso.sh loongarch
	python3 scripts/check_port_iso.py out/novus-loongarch.iso loongarch

check-port-iso: arm64-iso riscv64-iso loongarch-iso

# ---------------------------------------------------------------------------
# Host image toolchain (tools/, see tools/tools.mk)
# ---------------------------------------------------------------------------
# Included last, after every kernel rule: make takes the first target it
# sees as the default, and 'all' must stay that target. The host rules
# reuse CARGO, RUST_DIR and RUST_DEPS from the section above.
include tools/tools.mk

# Test pipeline: check / check-lint / smoke / pipeline (see tools/ci.mk).
include tools/ci.mk
