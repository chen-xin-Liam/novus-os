# Novus OS - host-side resource paths (acceptance item 0018).
#
# Included by the top-level Makefile. Override any variable from the
# environment or the command line to relocate a host installation; the
# defaults preserve the current layout. Guest VFS paths live in
# kernel/nvus_paths.h and are deliberately not configured here.
NOVUS_ROOT   ?= $(CURDIR)
NOVUS_OUT_DIR ?= $(NOVUS_ROOT)/out
NOVUS_BUILD_DIR ?= $(NOVUS_ROOT)/build
OVMF_DIR     ?= /usr/share/OVMF
OVMF_CODE    ?= $(OVMF_DIR)/OVMF_CODE_4M.fd
OVMF_VARS    ?= $(OVMF_DIR)/OVMF_VARS_4M.fd

export OVMF_DIR OVMF_CODE OVMF_VARS
