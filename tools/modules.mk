# Novus OS - explicit build-module registry.
#
# Included by the top-level Makefile after SRC is assembled and before OBJS
# is derived. This is the single place that declares which source prefix a
# module owns, which modules are enabled, and how one module is compiled on
# its own.
#
# Boundary rules enforced here:
#   * A module owns only its path prefix. No source is pulled in from another
#     module's prefix by an implicit rule or a wildcard.
#   * Cross-layer prerequisites (generated headers, blobs, stamps) must be
#     listed explicitly in the top-level Makefile and guarded by the owning
#     module's ENABLE_* flag; they are never discovered implicitly.
#   * MOD_<name>_SRC / MOD_<name>_OBJS may be replaced from the command line,
#     so an alternative implementation can be substituted without editing
#     any compile rule.
#
# Usage:
#   make module-list              list modules, enable state and object counts
#   make modules                  compile every enabled module's objects
#   make module-kernel            compile only the kernel module
#   make ENABLE_fs=0 all          build without the fs module's sources
#   make SRC_kernel='...' all     replace the kernel module's source set

NOVUS_MODULES := arch kernel drivers graphics wm fs security

# Default to the shipped configuration. Set any switch to 0 to drop that
# module from the EFI source/object sets and from the aggregate module target.
ENABLE_arch ?= 1
ENABLE_kernel ?= 1
ENABLE_drivers ?= 1
ENABLE_graphics ?= 1
ENABLE_wm ?= 1
ENABLE_fs ?= 1
ENABLE_security ?= 1

# Non-EFI artifact groups still need explicit switches so their generated
# dependencies can be disabled without leaving dangling prerequisites.
ENABLE_apps ?= 1
ENABLE_win32 ?= 1
ENABLE_novusd ?= 1

# Declared cross-module prerequisite: kernel/win32.c calls nwm_* and nd_*
# directly, so the compatibility layer cannot be built without the window
# manager and graphics modules. Stating it here turns what used to be a
# link-time accident into an explicit, checked build dependency.
ifeq ($(ENABLE_win32),1)
  ifneq ($(ENABLE_wm),1)
    $(error ENABLE_win32=1 requires ENABLE_wm=1 (kernel/win32.c uses nwm_*))
  endif
  ifneq ($(ENABLE_graphics),1)
    $(error ENABLE_win32=1 requires ENABLE_graphics=1 (kernel/win32.c uses nd_*))
  endif
endif

# Module ownership is expressed as an explicit path prefix match. A command
# line SRC_<module> value replaces that module's source set, which is the
# supported way to substitute an alternative implementation.
$(foreach m,$(NOVUS_MODULES),$(if $(findstring command,$(origin SRC_$(m))),$(eval MOD_$(m)_SRC := $(SRC_$(m))),$(eval MOD_$(m)_SRC := $(filter $(m)/%,$(SRC)))))
$(foreach m,$(NOVUS_MODULES),$(eval MOD_$(m)_ASM_SRC := $(filter $(m)/%,$(ASM_SRC))))
$(foreach m,$(NOVUS_MODULES),$(eval MOD_$(m)_OBJS := $(foreach src,$(MOD_$(m)_SRC) $(MOD_$(m)_ASM_SRC),build/$(subst /,_,$(basename $(src))).o)))

# Rebuild the pinned source list from enabled modules only. Order matches the
# historical SRC order so link layout stays unchanged: arch, kernel, drivers,
# graphics, wm, fs, security.
SRC := $(foreach m,$(NOVUS_MODULES),$(if $(filter 1,$(ENABLE_$(m))),$(MOD_$(m)_SRC)))
ASM_SRC := $(foreach m,$(NOVUS_MODULES),$(if $(filter 1,$(ENABLE_$(m))),$(MOD_$(m)_ASM_SRC)))

.PHONY: modules module-list $(foreach m,$(NOVUS_MODULES),module-$(m))

MODULE_LIST_CMD := $(foreach m,$(NOVUS_MODULES),printf '%-12s %-8s %s\n' '$(m)' '$(if $(filter 1,$(ENABLE_$(m))),yes,no)' '$(words $(MOD_$(m)_OBJS))';)

module-list:
	@printf '%-12s %-8s %s\n' MODULE ENABLE OBJECTS; $(MODULE_LIST_CMD)

modules: $(foreach m,$(NOVUS_MODULES),module-$(m))

$(foreach m,$(NOVUS_MODULES),$(eval module-$(m): $(if $(filter 1,$(ENABLE_$(m))),$(MOD_$(m)_OBJS))))
