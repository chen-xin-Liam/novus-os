/*
 * NVGPU - NVIDIA / RTX 5070 compatibility runtime for Novus OS.
 *
 * The kernel has no proprietary NVIDIA GSP firmware or signed shader
 * compiler, so this module does two things that can be implemented and
 * verified in-tree:
 *
 * 1. It identifies NVIDIA Blackwell (RTX 5070 / GB205, 10de:2f04) on the
 *    PCI bus and reports the real PCI identity, BAR availability and the
 *    driver state.  No register is written during probing.
 * 2. It provides a single software execution engine with compatibility
 *    entry points for the five APIs asked of an RTX card: CUDA, OpenCL,
 *    Vulkan, DirectX and OpenGL.  The engine owns a small device-memory
 *    arena, runs NVK bytecode kernels (SIMT-style thread grids) on the
 *    CPU and rasterises colour surfaces.  NCOpenGL (include/ncgl/ncgl.h)
 *    remains the fixed-point OpenGL 1.x renderer and is reported through
 *    the same device query.
 *
 * This is a real, callable compatibility subset, not a claim of full
 * Khronos / Microsoft conformance or of hardware acceleration: the RTX
 * 5070's GSP path stays disabled until signed firmware and a channel
 * implementation exist.  The query result says so explicitly in
 * `backend` and `detail`.
 *
 * The same header is used by kernel code, host tests (-DNVGPU_HOST) and
 * the SYS_NVGPU (84) gateway.
 */
#ifndef NOVUS_NVGPU_H
#define NOVUS_NVGPU_H

#ifdef NVGPU_HOST
#include <stdint.h>
typedef intptr_t nvgpu_word;
typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int32_t  INT32;
typedef int64_t  INT64;
#elif defined(__cppcc__)
/* cppcc (NUC userspace) has no libc headers: keep the ABI integer-only. */
typedef long nvgpu_word;
typedef unsigned char  UINT8;
typedef unsigned short UINT16;
typedef unsigned int   UINT32;
typedef unsigned long long UINT64;
typedef int            INT32;
typedef long long      INT64;
#else
/* kernel.h supplies UINT8/16/32/64 and INT32/64 before this header. */
typedef long nvgpu_word;
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NVGPU_ABI_VERSION 1u

#define NVGPU_VENDOR_NVIDIA 0x10DEu
#define NVGPU_DEVICE_RTX5070 0x2F04u
#define NVGPU_DEVICE_RTX5070TI 0x2C05u
#define NVGPU_DEVICE_RTX5080 0x2C02u
#define NVGPU_DEVICE_RTX5090 0x2B85u

#define NVGPU_ARCH_BLACKWELL_GB205 0x0205u
#define NVGPU_ARCH_BLACKWELL_GB203 0x0203u
#define NVGPU_ARCH_BLACKWELL_GB202 0x0202u
#define NVGPU_ARCH_UNKNOWN 0u

/* API bits returned in nvgpu_info_t.api_mask. */
#define NVGPU_API_BIT_VULKAN   (1u << 0)
#define NVGPU_API_BIT_CUDA     (1u << 1)
#define NVGPU_API_BIT_OPENGL   (1u << 2)
#define NVGPU_API_BIT_OPENCL   (1u << 3)
#define NVGPU_API_BIT_DIRECTX  (1u << 4)
#define NVGPU_API_BIT_ALL      0x1Fu

/* Runtime backend selection. */
#define NVGPU_BACKEND_NONE     0u
#define NVGPU_BACKEND_SOFTWARE 1u  /* NGCR CPU engine, works on any CPU */
#define NVGPU_BACKEND_HARDWARE 2u  /* reserved for a future GSP channel */

/* Flags on nvgpu_info_t.flags. */
#define NVGPU_FLAG_NVIDIA_GPU   (1u << 0)
#define NVGPU_FLAG_RTX5070      (1u << 1)
#define NVGPU_FLAG_MMIO_MAPPED  (1u << 2)
#define NVGPU_FLAG_GSP_REQUIRED (1u << 3)

#ifdef __cppcc__
typedef int nvgpu_api_t;
enum {
    NVGPU_API_VULKAN = 1,
    NVGPU_API_CUDA = 2,
    NVGPU_API_OPENGL = 3,
    NVGPU_API_OPENCL = 4,
    NVGPU_API_DIRECTX = 5,
};
#define NVGPU_INFO_TAG nvgpu_info
#else
typedef enum {
    NVGPU_API_VULKAN = 1,
    NVGPU_API_CUDA = 2,
    NVGPU_API_OPENGL = 3,
    NVGPU_API_OPENCL = 4,
    NVGPU_API_DIRECTX = 5,
} nvgpu_api_t;
#endif

#ifdef __cppcc__
struct nvgpu_info {
#else
typedef struct {
#endif
    UINT32 abi_version;
    UINT32 vendor_id;
    UINT32 device_id;
    UINT32 arch_id;
    UINT32 api_mask;
    UINT32 backend;
    UINT32 vram_mb;       /* SKU value: 12288 for RTX 5070 */
    UINT32 flags;
    char   name[32];      /* "GeForce RTX 5070 (GB205)" */
    char   driver[24];    /* "nvgpu-ngcr" */
    char   detail[64];    /* backend / GSP status */
#ifdef __cppcc__
};
#define nvgpu_info_t struct nvgpu_info
#else
} nvgpu_info_t;
#endif

/* Error codes (negative POSIX-style values). */
#define NVGPU_OK              0
#define NVGPU_ERR_NO_DEVICE  (-19)
#define NVGPU_ERR_INVALID    (-22)
#define NVGPU_ERR_NOSPACE    (-12)
#define NVGPU_ERR_NOMEM      (-12)
#define NVGPU_ERR_RANGE      (-34)
#define NVGPU_ERR_UNSUPPORTED (-95)
#define NVGPU_ERR_BUSY       (-16)

/* --------------------------------------------------------- gateway ops --- */
enum {
    NVGPU_OP_QUERY = 1,          /* a = ptr -> nvgpu_info_t */
    NVGPU_OP_API_SUPPORTED = 2,  /* a = nvgpu_api_t -> 1/0 */
    NVGPU_OP_MEM_ALLOC = 10,     /* a = bytes -> handle */
    NVGPU_OP_MEM_FREE = 11,      /* a = handle */
    NVGPU_OP_MEM_WRITE = 12,     /* a = handle, b = off, c = src, d = len */
    NVGPU_OP_MEM_READ = 13,      /* a = handle, b = off, c = dst, d = len */
    NVGPU_OP_MEM_FILL = 14,      /* a = handle, b = off, c = byte, d = len */
    NVGPU_OP_MEM_COPY = 15,      /* a = ptr -> nvgpu_copy_desc_t */
    NVGPU_OP_LAUNCH = 20,        /* a = ptr -> nvgpu_launch_desc_t */
    NVGPU_OP_SURFACE_CREATE = 30,/* a = w, b = h -> surface handle */
    NVGPU_OP_SURFACE_CLEAR = 31, /* a = handle, b = 0xAARRGGBB */
    NVGPU_OP_SURFACE_RECT = 32,  /* a = ptr -> nvgpu_rect_t */
    NVGPU_OP_SURFACE_TRIANGLE = 33, /* a = ptr -> nvgpu_triangle_t */
    NVGPU_OP_SURFACE_READ = 34,  /* a = handle, b = x, c = y -> pixel */
    NVGPU_OP_SURFACE_DESTROY = 35, /* a = handle */
};

/* ------------------------------------------------------- NVK compute VM ---
 *
 * A kernel is an array of 5-word instructions:
 *   word 0: op | (rd << 8) | (ra << 16) | (rb << 24)
 *   word 1: immediate (u32, or signed where noted)
 * Registers are 32-bit; r0..r15 exist.  Launch arguments are preloaded
 * into r0, r1, ... (up to 8).  Memory operands address the 1 MiB device
 * arena by byte offset and are bounds-checked on every access.
 */
#define NVK_INSN_WORDS 5u
#define NVK_REG_COUNT 16u
#define NVK_MAX_ARGS 8u

enum {
    NVK_OP_END = 0,   /* stop this thread */
    NVK_OP_MOVI,      /* rd = imm */
    NVK_OP_MOV,       /* rd = ra */
    NVK_OP_ADD,       /* rd = ra + rb */
    NVK_OP_SUB,       /* rd = ra - rb */
    NVK_OP_MUL,       /* rd = ra * rb */
    NVK_OP_MAD,       /* rd = ra * rb + imm */
    NVK_OP_ADDI,      /* rd = ra + imm */
    NVK_OP_SUBI,      /* rd = ra - imm */
    NVK_OP_AND,       /* rd = ra & rb */
    NVK_OP_OR,        /* rd = ra | rb */
    NVK_OP_XOR,       /* rd = ra ^ rb */
    NVK_OP_SHL,       /* rd = ra << rb */
    NVK_OP_SHR,       /* rd = ra >> rb (logical) */
    NVK_OP_SHLI,      /* rd = ra << imm */
    NVK_OP_SARI,      /* rd = (s32)ra >> imm */
    NVK_OP_LDW,       /* rd = *(u32 *)(arena + ra + imm) */
    NVK_OP_STW,       /* *(u32 *)(arena + ra + imm) = rb */
    NVK_OP_LDB,       /* rd = *(u8 *)(arena + ra + imm) */
    NVK_OP_STB,       /* *(u8 *)(arena + ra + imm) = rb & 0xff */
    NVK_OP_TIDX,      /* rd = linear thread id across the grid */
    NVK_OP_NTHREADS,  /* rd = total threads in the grid */
    NVK_OP_BGE,       /* if ra >= rb then pc = imm (word offset) */
    NVK_OP_BLT,       /* if ra <  rb then pc = imm */
    NVK_OP_BEQ,       /* if ra == rb then pc = imm */
    NVK_OP_BNE,       /* if ra != rb then pc = imm */
    NVK_OP_LIMIT
};

#ifdef __cppcc__
struct nvgpu_launch_desc {
#else
typedef struct {
#endif
    UINT32 magic;       /* NVGPU_LAUNCH_MAGIC */
    UINT32 flags;       /* must be 0 */
    UINT64 kernel;      /* pointer to NVK instructions (5 words each) */
    UINT32 kernel_words;
    UINT32 nargs;
    UINT64 args;        /* pointer to nargs u32 values, or 0 */
    UINT32 grid_x;
    UINT32 grid_y;
    UINT32 block_x;
    UINT32 block_y;
    UINT32 reserved;
#ifdef __cppcc__
};
#define nvgpu_launch_desc_t struct nvgpu_launch_desc
#else
} nvgpu_launch_desc_t;
#endif

#define NVGPU_LAUNCH_MAGIC 0x4E564B31u /* "NVK1" */

#ifdef __cppcc__
struct nvgpu_copy_desc {
#else
typedef struct {
#endif
    UINT32 dst_handle;
    UINT32 dst_off;
    UINT32 src_handle;
    UINT32 src_off;
    UINT32 len;
#ifdef __cppcc__
};
#define nvgpu_copy_desc_t struct nvgpu_copy_desc
#else
} nvgpu_copy_desc_t;
#endif

/* ------------------------------------------------------ graphics subset --- */

#define NVGPU_SURFACE_MAX_W 256u
#define NVGPU_SURFACE_MAX_H 256u
#define NVGPU_SURFACE_MAX   4u
#define NVGPU_SURFACE_CLEAR 0xFF000000u

#ifdef __cppcc__
struct nvgpu_rect {
#else
typedef struct {
#endif
    UINT32 surface;
    INT32  x;
    INT32  y;
    UINT32 w;
    UINT32 h;
    UINT32 argb;
#ifdef __cppcc__
};
#define nvgpu_rect_t struct nvgpu_rect
#else
} nvgpu_rect_t;
#endif

#ifdef __cppcc__
struct nvgpu_triangle {
#else
typedef struct {
#endif
    UINT32 surface;
    INT32  x0;
    INT32  y0;
    INT32  x1;
    INT32  y1;
    INT32  x2;
    INT32  y2;
    UINT32 argb;
#ifdef __cppcc__
};
#define nvgpu_triangle_t struct nvgpu_triangle
#else
} nvgpu_triangle_t;
#endif

/* -------------------------------------------------- runtime entry points --- */

/* Kernel bring-up: resets the engine, probes PCI via gpu.c and logs one
 * line.  Safe to call once after gpu_init(); host tests skip it. */
void nvgpu_init(void);

/* Query the selected device.  Returns 0 and fills `out`, or a negative
 * error when no supported device is present. */
int nvgpu_query_info(nvgpu_info_t *out);

/* Non-zero when `api` is served by the compatibility runtime. */
int nvgpu_api_supported(nvgpu_api_t api);
const char *nvgpu_api_name(nvgpu_api_t api);

/* Device memory arena (1 MiB, 4 KiB pages).  Handles are 1-based. */
int nvgpu_mem_alloc(UINT32 bytes);
int nvgpu_mem_free(UINT32 handle);
int nvgpu_mem_size(UINT32 handle, UINT32 *bytes_out);
int nvgpu_mem_write(UINT32 handle, UINT32 offset, const void *src, UINT32 len);
int nvgpu_mem_read(UINT32 handle, UINT32 offset, void *dst, UINT32 len);
int nvgpu_mem_fill(UINT32 handle, UINT32 offset, UINT8 value, UINT32 len);
int nvgpu_mem_copy(const nvgpu_copy_desc_t *c);
/* Byte offset of an allocation in the arena; kernels address memory with
 * this offset + an index.  Returns NVGPU_ERR_INVALID for a bad handle. */
int nvgpu_mem_addr(UINT32 handle, UINT32 *addr_out);

/* Run one NVK kernel synchronously over the grid.  Returns 0 on success;
 * malformed bytecode, bad arguments, memory faults and busy retries fail
 * without touching outside the arena. */
int nvgpu_launch(const nvgpu_launch_desc_t *desc);

/* Colour surfaces.  Surfaces are 32-bit ARGB (0xAARRGGBB). */
int nvgpu_surface_create(UINT32 width, UINT32 height);
int nvgpu_surface_clear(UINT32 surface, UINT32 argb);
int nvgpu_surface_rect(const nvgpu_rect_t *r);
int nvgpu_surface_triangle(const nvgpu_triangle_t *t);
int nvgpu_surface_read(UINT32 surface, UINT32 x, UINT32 y, UINT32 *argb_out);
int nvgpu_surface_destroy(UINT32 surface);

/* --------------------------------------------------- API front-end shims ---
 *
 * Each front end shares the arena, NVK VM and surfaces above.  They exist
 * so code written against one API label can drive the runtime through its
 * own entry point; `NVGPU_API_*` queries report them as software
 * compatibility backends, not as conformant Khronos/Microsoft stacks.
 */
int nvgpu_cuda_launch(const nvgpu_launch_desc_t *desc);
int nvgpu_opencl_enqueue(const nvgpu_launch_desc_t *desc);
int nvgpu_vulkan_dispatch(const nvgpu_launch_desc_t *desc);
int nvgpu_dx_dispatch(const nvgpu_launch_desc_t *desc);
int nvgpu_vulkan_draw_triangle(const nvgpu_triangle_t *tri);
int nvgpu_dx_draw_triangle(const nvgpu_triangle_t *tri);
int nvgpu_gl_draw_triangle(const nvgpu_triangle_t *tri);

/* Single syscall / call gateway (op: NVGPU_OP_*). */
nvgpu_word nvgpu_call(int op, nvgpu_word a, nvgpu_word b, nvgpu_word c,
                      nvgpu_word d);

/* Host-test hook: choose which PCI identity the query reports.  Not
 * compiled into the kernel build. */
#ifdef NVGPU_HOST
void nvgpu_host_set_device(UINT32 vendor, UINT32 device, UINT32 has_mmio);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NOVUS_NVGPU_H */
