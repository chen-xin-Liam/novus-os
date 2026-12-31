# ---------------------------------------------------------------------------
# Host image toolchain (tools/)
# ---------------------------------------------------------------------------
# Three host programs produce the artefacts M3 boots from. They are built
# with the host compiler and are not part of the kernel image:
#
#   mkfat      the FAT ESP image holding BOOTX64.EFI, the NovusFS system
#              image and the *.nkm modules. FAT is the one filesystem
#              every UEFI firmware reads without a driver of ours; the
#              type is picked from the image size (FAT16 while the cluster
#              count stays under the FAT32 minimum, FAT32 above it).
#   mkiso      wraps that ESP in an ISO 9660 image with an El Torito boot
#              entry, so the very same ESP also boots from a CD-ROM. The
#              catalog names it as a no-emulation EFI boot image - what the
#              UEFI specification describes for one and what every
#              distribution ships - and the ESP's contents are published as
#              an ISO directory tree as well, so the boot file is also at
#              /EFI/BOOT/BOOTX64.EFI where anyone can see it. The ISO's
#              unused system area gets a partition table pointing at the
#              embedded ESP, so the image written straight onto a USB stick
#              is bootable too.
#   mkfsnovus  a NovusFS system-partition image, compiled from the kernel's
#              own fs/novusfs/*.c. Sharing the source is the point: a
#              second implementation of the format could drift from the
#              kernel's and write images the kernel cannot mount.
#   mkdisk     a whole bootable disk (GPT, ESP, NovusFS) assembled on the
#              host from kernel/gpt.c, for `make install`.
#
# Nothing under tools/ is linked into NOVUS.EFI.

HOSTCC     ?= gcc
# _GNU_SOURCE: mkfsnovus sizes its output with ftruncate and seeks with
# fseeko, and -std=c11 would otherwise hide both behind __STRICT_ANSI__.
HOSTCFLAGS ?= -O2 -std=c11 -Wall -Wextra -D_GNU_SOURCE

TOOLS_OUT   := build/tools
MKFAT       := $(TOOLS_OUT)/mkfat
MKISO       := $(TOOLS_OUT)/mkiso
MKFSNOVUS   := $(TOOLS_OUT)/mkfsnovus
MKDISK      := $(TOOLS_OUT)/mkdisk
WPKG        := $(TOOLS_OUT)/wpkg
NOVUPKG     := $(TOOLS_OUT)/novupkg

# fs/novusfs is freestanding and declares memcpy/memset/memcmp itself,
# with a 64-bit length. Renaming them keeps those declarations from
# colliding with glibc's when the same sources are compiled for the host.
HOST_REMAP := -Dmemcpy=novus_memcpy -Dmemset=novus_memset \
              -Dmemcmp=novus_memcmp
HOST_INC   := -Ifs/novusfs -Iinclude -Ikernel -Iarch/x86_64/include -Ilib

# Same kernel headers, but never ahead of the host's own: `-Iinclude -Ikernel` also
# outranks <errno.h>, <sched.h>, <signal.h> and <usb.h> (kernel/ has files with
# those names), so a host tool that pulls in the C library picked up the
# kernel's headers instead. On MinGW this broke the disk tools outright:
# <stdlib.h> reaches malloc.h -> mm_malloc.h, whose `errno = EINVAL` then saw
# kernel/errno.h (SVC_* codes only) and the object died with "'EINVAL'
# undeclared; did you mean 'SVC_EINVAL'".  Tools that need "kernel.h"/"gpt.h"
# get them from `-idirafter`, which is searched after the system directories.
HOST_INC_TOOL := -Ifs/novusfs -Iinclude -Iarch/x86_64/include -Ilib -idirafter kernel

NOVUSFS_HOST_SRCS := fs/novusfs/super.c \
                     fs/novusfs/wal.c \
                     fs/novusfs/inode.c \
                     fs/novusfs/balloc.c \
                     fs/novusfs/dir.c \
                     fs/novusfs/novusfs.c \
                     fs/novusfs/rootfs.c \
                     fs/novusfs/merkle.c
NOVUSFS_HOST_OBJS := $(foreach s,$(NOVUSFS_HOST_SRCS),\
                       $(TOOLS_OUT)/$(subst /,_,$(basename $(s))).o)

# Same Rust crate, native target: mkfsnovus needs the very same CRC-32 and
# SHA-256 the kernel uses, and this is how it gets them.
RUST_HOST_LIB := build/rust-host/release/libnovuslib_rs.a

# ---------------------------------------------------------------------------
# Images
# ---------------------------------------------------------------------------
# Sizes in MiB (fractional values are allowed; mkfat rounds down to a whole
# 512-byte sector). The live ESP carries, on top of the boot files, a copy of
# itself (NOVUS/ESP.IMG) that the installer writes to a target disk, so
# it is necessarily the largest of the three images.
# mkfat now picks FAT16 for small images, so both images stay inside the
# 32 MiB limit imposed by the El Torito sector-count field: that field is
# 16 bits in 512-byte units, so exactly 32 MiB would wrap to zero and fail
# mkiso's catalog check. The live ESP also carries the signed test module
# and the demo NUC, which pushed 31 MiB past what the FAT and the 512-byte
# cluster rounding can hold.
#
# B-46: 31.5 MiB stopped being enough once the wallpaper package grew to
# 3.8 MiB - the live ESP holds NOVUS.EFI (4.0), SYSTEM.IMG (8), ESP.IMG
# (16) and WPAPERS.PKG (3.8) plus the module and the demo, which is 31.84
# MiB and the ISO target failed with "out of clusters". 31.99 MiB is the
# largest value that still leaves the El Torito field a real sector count
# (65516 of 65535), so the headroom is now ~0.15 MiB: the next thing that
# grows here needs a structural answer, not a bigger number.
#
# Both images also carry the wallpaper package (WPAPERS.PKG, about
# 3.7 MiB), which is what keeps the photos out of the loader: the boot stage
# stages the file into reserved pages and the kernel decodes it from there.
# The package is counted twice in the live ESP - once for itself, once inside
# the template - so it is the term that sets these two numbers.
SYS_SIZE_MB     ?= 8
ESP_TPL_SIZE_MB ?= 24
ESP_SIZE_MB     ?= 31

ESP_TPL   := out/esp-tpl.img
ESP_IMG   := out/esp.img
NOVUS_IMG := out/novus.img
ISO_IMG   := out/novus-live.iso
# Release metadata and distributive image names derive from the root VERSION
# file. The versioned name is what ships; the fixed name stays as the stable
# input for scripts and CI targets.
NOVUS_VERSION   := $(shell python3 scripts/gen_version.py --print NOVUS_VERSION)
RELEASE_ISO     := out/novus-live-$(NOVUS_VERSION).iso
RELEASE_DISK    := out/novus-desktop-$(NOVUS_VERSION).img
RELEASE_META    := out/.release-meta
INSTALL_ESP_IMG  := out/esp-install.img
INSTALL_ISO_IMG  := out/novus-install.iso
INSTALL_MARKER   := out/INSTALL.YES
INSTALL_TARGET   := out/install-target.img
NKM_TEST_H := security/nkm/nkm_test_module.h
DISK_IMG  := out/novus-disk.img

# The two sessions ship as two images, not as one image with a prompt. Each
# split ESP carries a marker file that the boot stage reads before it draws
# anything: DESKTOP.YES boots into the desktop, SHELL.YES into the shell
# alone. The marker is a build-time fact - the same kernel serves both.
ESP_DESKTOP      := out/esp-desktop.img
ESP_SHELL        := out/esp-shell.img
DISK_DESKTOP     := out/novus-desktop.img
DISK_SHELL       := out/novus-shell.img
MODE_DESKTOP_MARK := out/DESKTOP.YES
MODE_SHELL_MARK   := out/SHELL.YES
INSTALLED_MARK    := out/SYSROOT.YES
NKM_MOD   := out/test.nkm
WPKG_IMG  := out/wallpapers.pkg

# The photos are one file on the ESP, not part of the loader: the boot stage
# stages it into reserved pages and the kernel's wallpaper layer indexes into
# those pages (see tools/wpkg and graphics/nd_wallpaper.c). It goes into the
# install template as well as the live ESP, so a system installed from this
# medium keeps its wallpapers; a medium without the file still boots and the
# desktop paints a flat colour instead.
$(WPKG_IMG): $(WPKG) $(WP_IMGS) | out
	$(WPKG) $@ $(WP_IMGS)

.PHONY: wpkg-img
wpkg-img: $(WPKG_IMG)

# Size of the host-built disk image. The ESP template and the system
# partition together need a little over 20 MiB; the rest is room for the
# backup GPT and for whatever the installed system grows into.
DISK_SIZE_MB ?= 64

# Seed of the development signing key. Deterministic on purpose: the
# kernel carries the matching public key, so anyone regenerating the
# module gets the same key pair rather than a silently mismatched one.
NKM_SEED ?= $(shell python3 -c \
  "import hashlib;print(hashlib.sha256(b'novus nkm development signing key v1').hexdigest())")

.PHONY: tools esp novus-img disk-img iso iso-force run-iso install \
        nkm-test-module wpkg

tools: $(MKFAT) $(MKISO) $(MKFSNOVUS) $(MKDISK) $(WPKG) $(NOVUPKG)

$(TOOLS_OUT):
	mkdir -p $(TOOLS_OUT)

$(MKFAT): tools/mkfat/mkfat.c fs/novusfs/rootfs_layout.h | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) -Ifs/novusfs -o $@ $<

$(MKISO): tools/mkiso/mkiso.c fs/novusfs/rootfs_layout.h | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) -Ifs/novusfs -o $@ $<

$(WPKG): tools/wpkg/wpkg.c graphics/wpkg.h | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) -Itools/wpkg -o $@ $<

# novupkg: host-side update package builder (Rust, reuses kernel crypto).
$(NOVUPKG): tools/novupkg/src/main.rs tools/novupkg/src/crypto/mod.rs \
            tools/novupkg/Cargo.toml tools/novupkg/Cargo.lock | $(TOOLS_OUT)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found." >&2; exit 1; }
	cd tools/novupkg && CARGO_TARGET_DIR=$(CURDIR)/build/rust-host \
	$(CARGO) build --quiet
	cp $(CURDIR)/build/rust-host/debug/novupkg $@

# blkdev.h belongs to these interfaces: blkdev_t is built field by field and
# later read by code in another object, so a layout change (an added hook,
# say) has to rebuild every host object that describes the struct. Without
# this, an incremental build leaves one side compiled against the old layout
# and the new field reads whatever sits past the end of the old struct.
#
# rootfs_layout.h is the same story for the formatters: the directory tree,
# the mount table and the fsinfo/mounts.json payloads are compiled into
# fs/novusfs/*.o, so editing the layout without rebuilding those objects
# leaves `make disk-img iso` succeeding while the system volume still carries
# the previous tree - the new mount points simply are not on the medium.
HOST_BLKDEPS := include/novus/block.h kernel/kernel.h fs/novusfs/novusfs.h \
                fs/novusfs/rootfs_layout.h

# One rule per kernel filesystem source, flattened like the kernel's own
# object naming, so the host build and the kernel build never share an
# object file.
define HOST_FS_rule
$(TOOLS_OUT)/$(subst /,_,$(basename $(1))).o: $(1) $$(HOST_BLKDEPS) | $(TOOLS_OUT)
	$$(HOSTCC) $$(HOSTCFLAGS) $$(HOST_INC) $$(HOST_REMAP) -c $$< -o $$@
endef
$(foreach src,$(NOVUSFS_HOST_SRCS),$(eval $(call HOST_FS_rule,$(src))))

$(TOOLS_OUT)/tools_mkfsnovus_mkfsnovus.o: tools/mkfsnovus/mkfsnovus.c \
                                          $(HOST_BLKDEPS) \
                                          | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(HOST_INC_TOOL) $(HOST_REMAP) -c $< -o $@

$(TOOLS_OUT)/tools_mkdisk_mkdisk.o: tools/mkdisk/mkdisk.c $(HOST_BLKDEPS) \
                                    | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(HOST_INC_TOOL) $(HOST_REMAP) -c $< -o $@

# PE/COFF keeps the core rlib's .xdata unwind metadata, and --gc-sections
# cannot discard it the way it drops an unreferenced ELF debug section, so a
# Windows host link dies on an undefined rust_eh_personality. Novus never
# unwinds, so an empty definition is enough. ELF hosts carry no .xdata and get
# an empty prerequisite instead, which keeps the Linux link byte-identical.
ifeq ($(OS),Windows_NT)
RUST_UNWIND_STUB := $(TOOLS_OUT)/rust_unwind_stub.o
$(TOOLS_OUT)/rust_unwind_stub.o: tools/rust_unwind_stub.c | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) -c $< -o $@
else
RUST_UNWIND_STUB :=
endif

# The headers matter here: gpt.c reaches the block layer through
# blkdev.h, and part of that interface is inline, so a change to the
# header changes the object even though the .c file is untouched.
$(TOOLS_OUT)/kernel_gpt.o: kernel/gpt.c kernel/gpt.h include/novus/block.h \
                           | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) $(HOST_INC) $(HOST_REMAP) -c $< -o $@

# --gc-sections drops the rlib's unreferenced ELF debug sections on a Linux
# host. PE keeps .xdata as a live exception-directory entry instead, so a
# Windows link still resolves rust_eh_personality from the empty stub above;
# on ELF hosts the prerequisite is empty.
$(MKFSNOVUS): $(TOOLS_OUT)/tools_mkfsnovus_mkfsnovus.o $(NOVUSFS_HOST_OBJS) \
              $(RUST_UNWIND_STUB) $(RUST_HOST_LIB)
	$(HOSTCC) -Wl,--gc-sections -o $@ $^

# mkdisk writes the same GPT the boot-stage installer writes: kernel/gpt.c
# is linked in unchanged, so a host-built disk and a live-installed disk
# agree on where every partition starts.
$(MKDISK): $(TOOLS_OUT)/tools_mkdisk_mkdisk.o $(TOOLS_OUT)/kernel_gpt.o \
           $(RUST_UNWIND_STUB) $(RUST_HOST_LIB)
	$(HOSTCC) -Wl,--gc-sections -o $@ $^

$(RUST_HOST_LIB): $(RUST_DEPS)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found." >&2; exit 1; }
	cd $(RUST_DIR) && CARGO_TARGET_DIR=$(CURDIR)/build/rust-host \
	RUSTFLAGS="-C debuginfo=0" $(CARGO) build --release

# ---------------------------------------------------------------------------
# cppcc: C++11 compilation library and host-side tools
# ---------------------------------------------------------------------------

CPPCC_DIR        := user/cppcc
CPPCC_TARGET_DIR := $(CURDIR)/build/rust-cppcc
CPPCC_HOST_SUFFIX := $(if $(filter Windows_NT,$(OS)),.exe,)
CPPCC_HOST_BIN   := $(CPPCC_TARGET_DIR)/release/cppcc$(CPPCC_HOST_SUFFIX)
CPPCC_WIN64_BIN  := $(CPPCC_TARGET_DIR)/release/cppcc_to_win64$(CPPCC_HOST_SUFFIX)
CPPCC_LINUX_BIN  := $(CPPCC_TARGET_DIR)/release/cppcc_to_linux$(CPPCC_HOST_SUFFIX)
CPPCC            := $(TOOLS_OUT)/cppcc$(CPPCC_HOST_SUFFIX)
CPPCC_TO_WIN64   := $(TOOLS_OUT)/cppcc_to_win64$(CPPCC_HOST_SUFFIX)
CPPCC_TO_LINUX   := $(TOOLS_OUT)/cppcc_to_linux$(CPPCC_HOST_SUFFIX)
CPPCC_HELLO_SRC  := $(CPPCC_DIR)/examples/hello.cc
CPPCC_HELLO_NUC  := out/cppcc/hello.nuc
CPPCC_DEPS       := $(shell find $(CPPCC_DIR) -type f -not -path '$(CPPCC_DIR)/target/*' 2>/dev/null | sort)

CPPCC_CABI_DIR        := user/cppcc-cabi
CPPCC_CABI_TARGET_DIR := $(CURDIR)/build/rust-cppcc-cabi
CPPCC_CABI_BUILT      := $(if $(filter Windows_NT,$(OS)),$(CPPCC_CABI_TARGET_DIR)/release/cppcc_cabi.lib,$(CPPCC_CABI_TARGET_DIR)/release/libcppcc_cabi.a)
CPPCC_CABI_OUT        := $(TOOLS_OUT)/$(if $(filter Windows_NT,$(OS)),cppcc_cabi.lib,libcppcc_cabi.a)
CPPCC_CABI_DEPS       := $(shell find $(CPPCC_CABI_DIR) $(CPPCC_DIR) -type f -not -path '*/target/*' 2>/dev/null | sort)

.PHONY: cppcc cppcc-demo cppcc-cabi cppcc-to-win64 cppcc-to-linux cppcc-tools
cppcc: $(CPPCC)
cppcc-demo: $(CPPCC_HELLO_NUC)
cppcc-cabi: $(CPPCC_CABI_OUT)
cppcc-to-win64: $(CPPCC_TO_WIN64)
cppcc-to-linux: $(CPPCC_TO_LINUX)
cppcc-tools: $(CPPCC) $(CPPCC_TO_WIN64) $(CPPCC_TO_LINUX) $(CPPCC_CABI_OUT)

ifeq ($(CONFIG_USER_CPPCC),y)
all: $(CPPCC)
tools: $(CPPCC)
endif

ifeq ($(CONFIG_USER_CPPCC_MULTITARGET),y)
all: $(CPPCC_TO_WIN64) $(CPPCC_TO_LINUX) $(CPPCC_CABI_OUT)
tools: $(CPPCC_TO_WIN64) $(CPPCC_TO_LINUX) $(CPPCC_CABI_OUT)
endif

ifeq ($(CONFIG_USER_CPPCC),y)

$(CPPCC): $(CPPCC_DEPS) | $(TOOLS_OUT)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found in PATH; cannot build cppcc." >&2; exit 1; }
	cd $(CPPCC_DIR) && CARGO_TARGET_DIR=$(CPPCC_TARGET_DIR) $(CARGO) build --release
	cp $(CPPCC_HOST_BIN) $@

$(CPPCC_HELLO_NUC): $(CPPCC_HELLO_SRC) $(CPPCC) | out
	mkdir -p $(@D)
	$(CPPCC) $< -o $@

endif # CONFIG_USER_CPPCC

ifeq ($(CONFIG_USER_CPPCC_MULTITARGET),y)

$(CPPCC_TO_WIN64) $(CPPCC_TO_LINUX): $(CPPCC_DEPS) | $(TOOLS_OUT)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found in PATH; cannot build cppcc tools." >&2; exit 1; }
	cd $(CPPCC_DIR) && CARGO_TARGET_DIR=$(CPPCC_TARGET_DIR) $(CARGO) build --release
	cp $(CPPCC_WIN64_BIN) $(CPPCC_TO_WIN64)
	cp $(CPPCC_LINUX_BIN) $(CPPCC_TO_LINUX)

$(CPPCC_CABI_OUT): $(CPPCC_CABI_DEPS) | $(TOOLS_OUT)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found in PATH; cannot build cppcc C ABI." >&2; exit 1; }
	cd $(CPPCC_CABI_DIR) && CARGO_TARGET_DIR=$(CPPCC_CABI_TARGET_DIR) $(CARGO) build --release
	cp $(CPPCC_CABI_BUILT) $@

endif # CONFIG_USER_CPPCC_MULTITARGET

# ---------------------------------------------------------------------------
# Mochi -> NUC: the toolchain that turns a .mochi source into a NUC
# application
# ---------------------------------------------------------------------------
#
# Mochi lives in a submodule (user/mochi) and is compiled here rather than
# in its own tree, so the binaries land next to the other host tools in
# build/tools and nothing is ever written into the submodule - which is
# somebody else's working tree, and would show up as untracked files in it.
#
# Two binaries: `mochi -c` reads a .mochi source and writes a .nuc, and
# nucutil validates what came out. The validation runs at build time, for
# the same reason mkiso checks its own boot structures: a malformed
# application is otherwise discovered by whatever tries to load it, and by
# then the image is already on a disk.

MOCHI_DIR := user/mochi
MOCHI     := $(TOOLS_OUT)/mochi
NUCUTIL   := $(TOOLS_OUT)/nucutil

# codegen.c is the part that emits .text. It parses with the reader and
# writes through the format library, so all three belong in one binary;
# main.c's -c mode is the only caller. The host tool needs the format
# library alone.
MOCHI_LANG_SRC := $(MOCHI_DIR)/src/value.c $(MOCHI_DIR)/src/reader.c \
                  $(MOCHI_DIR)/src/env.c $(MOCHI_DIR)/src/eval.c \
                  $(MOCHI_DIR)/src/native.c $(MOCHI_DIR)/src/codegen.c \
                  $(MOCHI_DIR)/src/main.c
MOCHI_FMT_SRC  := $(MOCHI_DIR)/src/nucfmt.c
MOCHI_UTIL_SRC := $(MOCHI_DIR)/src/nucutil.c

# Mochi's backend covers the integer-arithmetic subset so far, and this is
# the sample written for it: (define a 6) (define b 7) (+ (* a b) 100).
# The other samples exercise closures, strings and lists, which the
# compiler does not emit yet - building them would fail the build.
NUC_APP_SRC := $(MOCHI_DIR)/samples/compile-demo.mochi
NUC_APP     := out/demo.nuc

# Empty unless the configuration asks for Mochi, so the ESP rule neither
# waits for the application nor names it.
# The submodule is optional. Without it there is no compiler to build an
# application with, so the ESP carries none - the kernel's own NUC self
# test still exercises the loader, so M4 does not depend on a checkout.
MOCHI_PRESENT := $(wildcard $(MOCHI_DIR)/src/codegen.c)

# There is one boot-stage demo slot: stage3.c reads APPS/DEMO.NUC. When
# cppcc is enabled it owns that slot; Mochi remains buildable explicitly
# with CONFIG_USER_CPPCC=n.
MOCHI_PACK_ENABLED := $(if $(and $(filter y,$(CONFIG_USER_MOCHI)),$(MOCHI_PRESENT),$(if $(filter y,$(CONFIG_USER_CPPCC)),,y)),y,)
NUC_ESP_DEPS := $(if $(filter y,$(MOCHI_PACK_ENABLED)),$(NUC_APP))
NUC_ESP_ARGS := $(if $(filter y,$(MOCHI_PACK_ENABLED)),$(NUC_APP):APPS/DEMO.NUC)
CPPCC_ESP_DEPS := $(if $(filter y,$(CONFIG_USER_CPPCC)),$(CPPCC_HELLO_NUC))
CPPCC_ESP_ARGS := $(if $(filter y,$(CONFIG_USER_CPPCC)),$(CPPCC_HELLO_NUC):DEMO.NUC)

.PHONY: mochi-tools nuc-apps
mochi-tools: $(MOCHI) $(NUCUTIL)
nuc-apps: $(NUC_APP)

ifneq ($(MOCHI_PRESENT),)

$(MOCHI): $(MOCHI_LANG_SRC) $(MOCHI_FMT_SRC) $(MOCHI_DIR)/include/mochi.h \
          $(MOCHI_DIR)/include/nucfmt.h $(MOCHI_DIR)/include/codegen.h \
          | $(TOOLS_OUT)
	@test -f $(MOCHI_DIR)/src/codegen.c || { echo "ERROR: $(MOCHI_DIR) is empty - run: git submodule update --init" >&2; exit 1; }
	$(HOSTCC) $(HOSTCFLAGS) -I$(MOCHI_DIR)/include $(MOCHI_LANG_SRC) \
	$(MOCHI_FMT_SRC) -o $@ -lm

$(NUCUTIL): $(MOCHI_UTIL_SRC) $(MOCHI_FMT_SRC) $(MOCHI_DIR)/include/nucfmt.h \
            | $(TOOLS_OUT)
	$(HOSTCC) $(HOSTCFLAGS) -I$(MOCHI_DIR)/include $(MOCHI_UTIL_SRC) \
	$(MOCHI_FMT_SRC) -o $@ -lm

# One source in, one .nuc out, validated before anything packs it.
$(NUC_APP): $(NUC_APP_SRC) $(MOCHI) $(NUCUTIL) | out
	$(MOCHI) -c $< -o $@
	$(NUCUTIL) validate $@

# The same for any sample, by hand: `make out/fib.nuc` compiles
# user/mochi/samples/fib.mochi. Most of them need more of the backend
# than exists - the compiler says so itself, and the build stops there
# rather than packing something that cannot run.
out/%.nuc: $(MOCHI_DIR)/samples/%.mochi $(MOCHI) $(NUCUTIL) | out
	$(MOCHI) -c $< -o $@
	$(NUCUTIL) validate $@

endif # MOCHI_PRESENT

# ---------------------------------------------------------------------------
# Image targets
# ---------------------------------------------------------------------------

novus-img: $(NOVUS_IMG)

# Outline faces committed under third_party/fonts are seeded into the user's
# drop folder /Novus/font, where the kernel picks the first one that parses.
# An empty or absent directory simply leaves the folder empty: dropping a
# .ttf onto a running system works the same way, it is read on next boot.
FONT_SRC := $(sort $(wildcard third_party/fonts/*.ttf third_party/fonts/*.otf third_party/fonts/*.ttc))
FONT_PUT := $(foreach f,$(FONT_SRC),--put $(f) /Novus/font/$(notdir $(f)))
# Only the bitmap atlas is seeded, not the outline face as well. With both,
# mkfsnovus still verified and the mount and font load both worked, but the
# volume was left with no free blocks, so every NovusFS write failed with
# "bmap out of blocks" - the boot-time VFS selftest, and with it the
# first-run wizard's account file. The bitmap atlas is what the desktop
# renders with when no outline face is present, so the desktop looks the
# same; a volume that carries both needs the account area reserved at format
# time rather than left to the allocator.
FONT_PUT :=

# The system partition: formatted and Merkle-built by the kernel's own
# filesystem code, so its root hash is already in the superblock.
# The Unicode font (graphics/nd_font_data.bin, ~3.5 MiB) is seeded into the
# system partition instead of being linked into NOVUS.EFI: the volume is a
# fixed 8 MiB, so the EFI shrinks while the FAT images do not grow. The
# kernel reads /font.bin during the boot-stage mount window and caches it.
# Build-time metadata: os-release is deterministic (VERSION only), while
# RELEASE records the build timestamp, host and git commit of this build.
$(RELEASE_META): VERSION components.toml assets/terms.toml scripts/gen_version.py scripts/gen_components.py | out
	python3 scripts/gen_version.py --release out
	python3 scripts/gen_components.py --release out
	@touch $@

.PHONY: release-meta
release-meta: | out
	python3 scripts/gen_version.py --release out
	python3 scripts/gen_components.py --release out

$(NOVUS_IMG): $(MKFSNOVUS) graphics/nd_font_data.bin $(FONT_SRC) $(RELEASE_META) | out
	MSYS2_ARG_CONV_EXCL='*' $(MKFSNOVUS) $@ $(SYS_SIZE_MB) --put graphics/nd_font_data.bin /Novus/fonts/font.bin --put out/os-release /etc/os-release --put out/components.json /etc/components.json $(FONT_PUT)

esp: $(ESP_IMG)

# ESP template: what the installer writes to a target disk's ESP. Built
# separately from the live ESP because an image cannot contain itself. It
# carries the cppcc smoke program too, so a disk image written to a USB
# stick runs the same M7 demo the live medium does.
$(ESP_TPL): $(MKFAT) out/NOVUS.EFI $(NOVUS_IMG) $(WPKG_IMG) \
			$(NUC_ESP_DEPS) $(CPPCC_ESP_DEPS) $(INSTALLED_MARK) | out
	$(MKFAT) $@ $(ESP_TPL_SIZE_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG $(INSTALLED_MARK):SYSROOT.YES \
	$(WPKG_IMG):WPAPERS.PKG \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS)

$(INSTALLED_MARK): | out
	@printf 'Novus OS: use the installed system partition\n' > $@

# The marker files. One line of content each, so the image is self-describing
# when its ESP is mounted on a host; the boot stage only tests for presence.
$(MODE_DESKTOP_MARK): | out
	@printf 'Novus OS: this image boots the desktop session\n' > $@

$(MODE_SHELL_MARK): | out
	@printf 'Novus OS: this image boots the shell session only\n' > $@

# The two session images. Same payload as the installer's ESP template, plus
# the marker that names the session, so a stick written with either one boots
# straight in without a prompt.
$(ESP_DESKTOP): $(MKFAT) out/NOVUS.EFI $(NOVUS_IMG) $(WPKG_IMG) \
			$(NUC_ESP_DEPS) $(CPPCC_ESP_DEPS) $(MODE_DESKTOP_MARK) $(INSTALLED_MARK) | out
	$(MKFAT) $@ $(ESP_TPL_SIZE_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG $(INSTALLED_MARK):SYSROOT.YES \
	$(WPKG_IMG):WPAPERS.PKG \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS) \
	$(MODE_DESKTOP_MARK):DESKTOP.YES

$(ESP_SHELL): $(MKFAT) out/NOVUS.EFI $(NOVUS_IMG) $(WPKG_IMG) \
			$(NUC_ESP_DEPS) $(CPPCC_ESP_DEPS) $(MODE_SHELL_MARK) $(INSTALLED_MARK) | out
	$(MKFAT) $@ $(ESP_TPL_SIZE_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG $(INSTALLED_MARK):SYSROOT.YES \
	$(WPKG_IMG):WPAPERS.PKG \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS) \
	$(MODE_SHELL_MARK):SHELL.YES

# The live ESP. BOOTX64.EFI is the firmware's default fallback path;
# NOVUS/SYSTEM.IMG is the live root; WPAPERS.PKG is the photo package the wallpaper
# layer stages; APPS/DEMO.NUC is staged for the boot-stage NUC loader.
# ESP.IMG (the install template) is published in the ISO directory tree
# instead — the installer reads it from the CD-ROM mount point.
$(ESP_IMG): $(MKFAT) out/NOVUS.EFI $(NOVUS_IMG) \
			$(NUC_ESP_DEPS) $(CPPCC_ESP_DEPS) $(WPKG_IMG) | out
	$(MKFAT) $@ $(ESP_SIZE_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG \
	$(WPKG_IMG):WPAPERS.PKG \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS)

# A signed test module, produced by the same Ed25519 code the kernel
# verifies with. One nkmgen run writes both outputs - the C array the
# kernel compiles in and the plain file the boot stage reads off the ESP -
# so both are listed as targets of the one recipe; naming only the file
# here would leave a deleted header unrecreated.
$(NKM_TEST_H) $(NKM_MOD): $(RUST_DEPS)
	@test -n "$(CARGO)" || { echo "ERROR: cargo not found." >&2; exit 1; }
	cd tools/nkmgen && CARGO_TARGET_DIR=$(CURDIR)/build/rust-host \
	$(CARGO) run --quiet -- mkmod "$(NKM_SEED)" 1 \
	../../$(NKM_TEST_H) ../../$(NKM_MOD)

# 'iso' is phony, so this recipe always runs and naming the artifact is
# what keeps an up-to-date tree from looking like nothing happened. Only
# the rule below rebuilds, and only when a real input changed.
iso: $(ISO_IMG) $(RELEASE_ISO)
	@echo "iso: $(ISO_IMG) ($(shell wc -c < $(ISO_IMG) 2>/dev/null || echo 0) bytes)"
	@echo "iso: $(RELEASE_ISO) ($(shell wc -c < $(RELEASE_ISO) 2>/dev/null || echo 0) bytes)"

$(RELEASE_ISO): $(ISO_IMG)
	cp $< $@

# Server edition ISO: the same layout as the live ISO, built from the
# text-only kernel (`make server`). It carries the text installer over the
# serial console, so the medium can also install to a disk.
SERVER_ISO := out/novus-server.iso

$(SERVER_ISO): $(MKISO) $(ESP_IMG) out/NOVUS.EFI $(NOVUS_IMG) $(ESP_TPL) | out
	$(MKISO) $@ $(ESP_IMG) NOVUS_SERVER \
	--file EFI/BOOT/BOOTX64.EFI out/NOVUS.EFI \
	--file SYSTEM.IMG $(NOVUS_IMG) \
	--file ESP.IMG $(ESP_TPL)

server-iso: $(SERVER_ISO)
	@echo "server-iso: $(SERVER_ISO) ($(shell wc -c < $(SERVER_ISO) 2>/dev/null || echo 0) bytes)"

# The ISO holds the ESP twice, for two readers: embedded as the El Torito
# boot image, which is what boots it, and published as a directory tree,
# which is what makes it an image you can open - the boot file sits at
# /EFI/BOOT/BOOTX64.EFI where a firmware looks for it and so does anyone
# mounting the disc.
#
# ESP.IMG here is the install template, not the live ESP: it is what the
# installer copies onto the target disk's system partition, so it carries
# the boot loader and the system image and nothing else.
$(ISO_IMG): $(MKISO) $(ESP_IMG) out/NOVUS.EFI $(NOVUS_IMG) $(ESP_TPL) | out
	$(MKISO) $@ $(ESP_IMG) NOVUS_LIVE \
	--file EFI/BOOT/BOOTX64.EFI out/NOVUS.EFI \
	--file SYSTEM.IMG $(NOVUS_IMG) \
	--file ESP.IMG $(ESP_TPL)

# A live ISO that also publishes the host's testapp/ folder at /TESTAPP.
# The files live in the ISO directory tree, not in the El Torito boot image,
# so a 300 MiB installer does not have to fit in the 32 MiB ESP. The running
# system sees them through its auto-mounted /media/cdrom0 (mountcfg).
TESTAPP_DIR     ?= testapp
TESTAPP_SRC     := $(sort $(wildcard $(TESTAPP_DIR)/*))
TESTAPP_ISO     := out/novus-testapp.iso
TESTAPP_ESP     := out/esp-testapp.img
TESTAPP_ESP_MB  ?= 24
TESTAPP_ISO_ARGS := $(foreach f,$(TESTAPP_SRC),--file testapp/$(notdir $(f)) $(f))

.PHONY: iso-testapp test-testapp
iso-testapp: $(TESTAPP_ISO)
	@echo "iso-testapp: $(TESTAPP_ISO) ($(shell wc -c < $(TESTAPP_ISO) 2>/dev/null || echo 0) bytes)"

# A trimmed live ESP: the regular one also embeds ESP.IMG (the install
# template), which together with the current 5 MiB EFI and 8 MiB system image
# no longer fits the 16 MiB template. The testapp disc is for running the
# bundled installers, so the install template is not needed here. It still
# stays under the El Torito 32 MiB limit.
$(TESTAPP_ESP): $(MKFAT) out/NOVUS.EFI $(NOVUS_IMG) $(WPKG_IMG) | out
	$(MKFAT) $@ $(TESTAPP_ESP_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG \
	$(WPKG_IMG):WPAPERS.PKG \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS)

$(TESTAPP_ISO): $(MKISO) $(TESTAPP_ESP) out/NOVUS.EFI $(NOVUS_IMG) $(TESTAPP_SRC) | out
	$(MKISO) $@ $(TESTAPP_ESP) NOVUS_TESTAPP \
	--file EFI/BOOT/BOOTX64.EFI out/NOVUS.EFI \
	--file SYSTEM.IMG $(NOVUS_IMG) \
	$(TESTAPP_ISO_ARGS)

# Host-side structural check: the ISO really carries every source file at
# /TESTAPP with the right size. No QEMU needed, so it is fast enough for a
# normal `make test-testapp` after editing testapp/.
test-testapp: $(TESTAPP_ISO)
	python3 scripts/check_testapp_iso.py $(TESTAPP_ISO) $(TESTAPP_DIR)

# Throw the ISO away and rebuild it whatever make thinks about timestamps.
iso-force:
	rm -f $(ISO_IMG)
	$(MAKE) iso

# Structural check: the same standard root tree must be present in the
# writable system image, both FAT ESP images and both ISO descriptor trees.
.PHONY: check-rootfs
check-rootfs: $(NOVUS_IMG) $(ESP_TPL) $(ESP_IMG) $(ISO_IMG)
	python3 scripts/check_rootfs.py out

run-iso: iso
	scripts/run-iso.sh "$(MEM)"

# Installer test harness: a live ISO that carries the unattended INSTALL.YES
# marker, plus a blank 5 GiB disk the wizard may overwrite. The marker and
# target are kept out of the normal ISO so `make run-iso` still boots a live
# desktop. Both files are sparse/empty until the installer writes them.
$(INSTALL_MARKER): | out
	: > $@

$(INSTALL_ESP_IMG): $(MKFAT) $(INSTALL_MARKER) out/NOVUS.EFI $(NOVUS_IMG) \
			$(WPKG_IMG) \
			$(NUC_ESP_DEPS) $(CPPCC_ESP_DEPS) | out
	$(MKFAT) $@ $(ESP_SIZE_MB) \
	out/NOVUS.EFI:EFI/BOOT/BOOTX64.EFI \
	$(NOVUS_IMG):SYSTEM.IMG \
	$(WPKG_IMG):WPAPERS.PKG \
	$(INSTALL_MARKER):INSTALL.YES \
	$(NUC_ESP_ARGS) $(CPPCC_ESP_ARGS)

$(INSTALL_ISO_IMG): $(MKISO) $(INSTALL_ESP_IMG) out/NOVUS.EFI $(NOVUS_IMG) \
			$(ESP_TPL) | out
	$(MKISO) $@ $(INSTALL_ESP_IMG) NOVUS_LIVE \
	--file EFI/BOOT/BOOTX64.EFI out/NOVUS.EFI \
	--file SYSTEM.IMG $(NOVUS_IMG) \
	--file ESP.IMG $(ESP_TPL)

$(INSTALL_TARGET): | out
	truncate -s 5G $@

iso-install: $(INSTALL_ISO_IMG)
	@echo "iso-install: $(INSTALL_ISO_IMG) ($(shell wc -c < $(INSTALL_ISO_IMG) 2>/dev/null || echo 0) bytes)"

run-install: iso-install $(INSTALL_TARGET)
	scripts/run-iso.sh "$(MEM)" "$(INSTALL_TARGET)" "$(INSTALL_ISO_IMG)"

# A complete bootable disk: GPT, ESP and the NovusFS system partition,
# the same layout the live installer writes. Built here so a device or an
# image file can be seeded without a running Novus.
disk-img: $(DISK_DESKTOP) $(DISK_SHELL) $(RELEASE_DISK)

$(RELEASE_DISK): $(DISK_DESKTOP)
	cp $< $@

$(DISK_IMG): $(MKDISK) $(ESP_TPL) $(NOVUS_IMG) | out
	$(MKDISK) $@ $(DISK_SIZE_MB) $(ESP_TPL) $(NOVUS_IMG)

# The deliverables: one disk image per session. Writing either to a stick
# gives a machine that boots into that session and stays there.
$(DISK_DESKTOP): $(MKDISK) $(ESP_DESKTOP) $(NOVUS_IMG) | out
	$(MKDISK) $@ $(DISK_SIZE_MB) $(ESP_DESKTOP) $(NOVUS_IMG)

$(DISK_SHELL): $(MKDISK) $(ESP_SHELL) $(NOVUS_IMG) | out
	$(MKDISK) $@ $(DISK_SIZE_MB) $(ESP_SHELL) $(NOVUS_IMG)

# Write a prepared disk image to a device or to a file. Refuses to touch
# anything that is not explicitly named on the command line.
install: disk-img
	DEVICE="$(DEVICE)" scripts/install.sh

# Regenerate the signed test module by hand after changing the NKM
# layout or the root key. The build already does this through the
# out/test.nkm rule, which is what the ESP carries.
nkm-test-module: $(NKM_TEST_H) $(NKM_MOD)
