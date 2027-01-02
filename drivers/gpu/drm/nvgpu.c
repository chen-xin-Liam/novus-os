/*
 * NVGPU - NVIDIA / RTX 5070 compatibility runtime for Novus OS.
 * See include/nvgpu/nvgpu.h for the contract and the honest scope.
 */
#ifdef NVGPU_HOST
#include <stdlib.h>
typedef uintptr_t nv_uptr;
#else
#include "kernel.h"
#include "heap.h"
#include "sched.h"
#include "idt.h"
#include "novus/drm.h"
#include "nvgpu_kernel.h"
typedef UINT64 nv_uptr;
#endif
#include <nvgpu/nvgpu.h>

#define NVGPU_POOL_BYTES (1024u * 1024u)
#define NVGPU_PAGE_BYTES 4096u
#define NVGPU_POOL_PAGES (NVGPU_POOL_BYTES / NVGPU_PAGE_BYTES)
#define NVGPU_MAX_MEM 32u
#define NVGPU_MAX_THREADS 65536u
#define NVGPU_MAX_STEPS 4096u
#define NVGPU_TRI_MAX_PIXELS (NVGPU_SURFACE_MAX_W * NVGPU_SURFACE_MAX_H)

typedef struct {
    UINT32 used;
    UINT32 start_page;
    UINT32 pages;
    UINT32 size;
} nv_mem_t;

typedef struct {
    UINT32 used;
    UINT32 w;
    UINT32 h;
    UINT32 pixels[NVGPU_TRI_MAX_PIXELS];
} nv_surface_t;

static UINT8  g_pool[NVGPU_POOL_BYTES] __attribute__((aligned(16)));
static UINT8  g_page_used[NVGPU_POOL_PAGES];
static nv_mem_t g_mem[NVGPU_MAX_MEM];
static nv_surface_t g_surfaces[NVGPU_SURFACE_MAX];
static int    g_launch_busy;

#ifdef NVGPU_HOST
static UINT32 g_host_vendor = NVGPU_VENDOR_NVIDIA;
static UINT32 g_host_device = NVGPU_DEVICE_RTX5070;
static UINT32 g_host_mmio = 1u;

void nvgpu_host_set_device(UINT32 vendor, UINT32 device, UINT32 has_mmio) {
    g_host_vendor = vendor;
    g_host_device = device;
    g_host_mmio = has_mmio;
    nvgpu_init();
}
#endif

static void nv_zero(void *p, UINT32 n) {
    UINT8 *b = (UINT8 *)p;
    UINT32 i;
    for (i = 0; i < n; i++) b[i] = 0;
}

static void nv_copy(void *dst, const void *src, UINT32 n) {
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    UINT32 i;
    for (i = 0; i < n; i++) d[i] = s[i];
}

static void nv_str(char *dst, UINT32 cap, const char *src) {
    UINT32 i = 0;
    if (cap == 0) return;
    while (i + 1u < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static UINT32 nv_ld32(const UINT8 *p) {
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
           ((UINT32)p[3] << 24);
}

static void nv_st32(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)(v & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)((v >> 16) & 0xFFu);
    p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static const char *sku_name(UINT32 device, UINT32 *arch, UINT32 *vram_mb,
                            UINT32 *is_5070) {
    *is_5070 = 0;
    switch (device) {
    case NVGPU_DEVICE_RTX5070:
        *arch = NVGPU_ARCH_BLACKWELL_GB205;
        *vram_mb = 12288u;
        *is_5070 = 1u;
        return "GeForce RTX 5070 (GB205)";
    case NVGPU_DEVICE_RTX5070TI:
        *arch = NVGPU_ARCH_BLACKWELL_GB203;
        *vram_mb = 16384u;
        return "GeForce RTX 5070 Ti (GB203)";
    case NVGPU_DEVICE_RTX5080:
        *arch = NVGPU_ARCH_BLACKWELL_GB203;
        *vram_mb = 16384u;
        return "GeForce RTX 5080 (GB203)";
    case NVGPU_DEVICE_RTX5090:
        *arch = NVGPU_ARCH_BLACKWELL_GB202;
        *vram_mb = 32768u;
        return "GeForce RTX 5090 (GB202)";
    default:
        *arch = NVGPU_ARCH_UNKNOWN;
        *vram_mb = 0u;
        return "NVIDIA GPU (NVGPU compat)";
    }
}

void nvgpu_init(void) {
    UINT32 i;
    for (i = 0; i < NVGPU_POOL_PAGES; i++) g_page_used[i] = 0;
    for (i = 0; i < NVGPU_MAX_MEM; i++) g_mem[i].used = 0;
    for (i = 0; i < NVGPU_SURFACE_MAX; i++) g_surfaces[i].used = 0;
    g_launch_busy = 0;
#ifndef NVGPU_HOST
    {
        nvgpu_info_t info;
        if (nvgpu_query_info(&info) == NVGPU_OK) {
            kputs("[NVGPU] ");
            kputs(info.name);
            kputs(" vendor=");
            kputs_hex(info.vendor_id);
            kputs(":device=");
            kputs_hex(info.device_id);
            kputs(" api=0x");
            kputs_hex(info.api_mask);
            kputs(" backend=software (GSP required for hardware)\n");
        } else {
            kputs("[NVGPU] no NVIDIA GPU detected; software compatibility engine idle\n");
        }
    }
#endif
}

int nvgpu_query_info(nvgpu_info_t *out) {
    UINT32 vendor, device, has_mmio;
#ifdef NVGPU_HOST
    vendor = g_host_vendor;
    device = g_host_device;
    has_mmio = g_host_mmio;
#else
    vendor = gpu_vendor();
    device = gpu_device();
    has_mmio = (gpu_mmio_phys() != 0u) ? 1u : 0u;
#endif
    if (out == 0) return NVGPU_ERR_INVALID;
    if (vendor != NVGPU_VENDOR_NVIDIA) {
        nv_zero(out, (UINT32)sizeof(*out));
        return NVGPU_ERR_NO_DEVICE;
    }
    nv_zero(out, (UINT32)sizeof(*out));
    out->abi_version = NVGPU_ABI_VERSION;
    out->vendor_id = vendor;
    out->device_id = device;
    {
        UINT32 vram = 0, is_5070 = 0, arch = 0;
        const char *name = sku_name(device, &arch, &vram, &is_5070);
        out->arch_id = arch;
        out->vram_mb = vram;
        out->api_mask = NVGPU_API_BIT_ALL;
        out->backend = NVGPU_BACKEND_SOFTWARE;
        out->flags = NVGPU_FLAG_NVIDIA_GPU | NVGPU_FLAG_GSP_REQUIRED;
        if (is_5070) out->flags |= NVGPU_FLAG_RTX5070;
        if (has_mmio) out->flags |= NVGPU_FLAG_MMIO_MAPPED;
        nv_str(out->name, (UINT32)sizeof(out->name), name);
        nv_str(out->driver, (UINT32)sizeof(out->driver), "nvgpu-ngcr");
        nv_str(out->detail, (UINT32)sizeof(out->detail),
               "NGCR CPU compatibility; GSP signed firmware needed for HW");
    }
    return NVGPU_OK;
}

const char *nvgpu_api_name(nvgpu_api_t api) {
    switch (api) {
    case NVGPU_API_VULKAN: return "Vulkan";
    case NVGPU_API_CUDA: return "CUDA";
    case NVGPU_API_OPENGL: return "OpenGL";
    case NVGPU_API_OPENCL: return "OpenCL";
    case NVGPU_API_DIRECTX: return "DirectX";
    default: return "unknown";
    }
}

int nvgpu_api_supported(nvgpu_api_t api) {
    nvgpu_info_t info;
    UINT32 bit;
    switch (api) {
    case NVGPU_API_VULKAN: bit = NVGPU_API_BIT_VULKAN; break;
    case NVGPU_API_CUDA: bit = NVGPU_API_BIT_CUDA; break;
    case NVGPU_API_OPENGL: bit = NVGPU_API_BIT_OPENGL; break;
    case NVGPU_API_OPENCL: bit = NVGPU_API_BIT_OPENCL; break;
    case NVGPU_API_DIRECTX: bit = NVGPU_API_BIT_DIRECTX; break;
    default: return 0;
    }
    if (nvgpu_query_info(&info) != NVGPU_OK) return 0;
    return (info.api_mask & bit) != 0u ? 1 : 0;
}

/* ------------------------------------------------------------- memory --- */

static int pool_alloc_pages(UINT32 pages, UINT32 *start_out) {
    UINT32 i, run = 0;
    if (pages == 0u || pages > NVGPU_POOL_PAGES) return -1;
    for (i = 0; i < NVGPU_POOL_PAGES; i++) {
        if (g_page_used[i] == 0u) {
            run++;
            if (run == pages) {
                UINT32 start = i + 1u - pages;
                UINT32 j;
                for (j = start; j < start + pages; j++) g_page_used[j] = 1u;
                *start_out = start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
    return -1;
}

static void pool_free_pages(UINT32 start, UINT32 pages) {
    UINT32 i;
    for (i = 0; i < pages && start + i < NVGPU_POOL_PAGES; i++) {
        g_page_used[start + i] = 0u;
    }
}

static nv_mem_t *mem_lookup(UINT32 handle) {
    if (handle == 0u || handle > NVGPU_MAX_MEM) return 0;
    if (g_mem[handle - 1u].used == 0u) return 0;
    return &g_mem[handle - 1u];
}

int nvgpu_mem_alloc(UINT32 bytes) {
    UINT32 i, pages, start = 0;
    if (bytes == 0u || bytes > NVGPU_POOL_BYTES) return NVGPU_ERR_NOSPACE;
    for (i = 0; i < NVGPU_MAX_MEM; i++) {
        if (g_mem[i].used == 0u) break;
    }
    if (i == NVGPU_MAX_MEM) return NVGPU_ERR_NOSPACE;
    pages = (bytes + NVGPU_PAGE_BYTES - 1u) / NVGPU_PAGE_BYTES;
    if (pool_alloc_pages(pages, &start) != 0) return NVGPU_ERR_NOSPACE;
    g_mem[i].used = 1u;
    g_mem[i].start_page = start;
    g_mem[i].pages = pages;
    g_mem[i].size = bytes;
    return (int)(i + 1u);
}

int nvgpu_mem_free(UINT32 handle) {
    nv_mem_t *m = mem_lookup(handle);
    if (m == 0) return NVGPU_ERR_INVALID;
    pool_free_pages(m->start_page, m->pages);
    m->used = 0u;
    return NVGPU_OK;
}

int nvgpu_mem_size(UINT32 handle, UINT32 *bytes_out) {
    nv_mem_t *m = mem_lookup(handle);
    if (m == 0 || bytes_out == 0) return NVGPU_ERR_INVALID;
    *bytes_out = m->size;
    return NVGPU_OK;
}

int nvgpu_mem_addr(UINT32 handle, UINT32 *addr_out) {
    nv_mem_t *m = mem_lookup(handle);
    if (m == 0 || addr_out == 0) return NVGPU_ERR_INVALID;
    *addr_out = m->start_page * NVGPU_PAGE_BYTES;
    return NVGPU_OK;
}

static int mem_range(nv_mem_t *m, UINT32 off, UINT32 len, UINT32 *abs_out) {
    if (m == 0) return NVGPU_ERR_INVALID;
    if (off > m->size || len > m->size - off) return NVGPU_ERR_RANGE;
    *abs_out = m->start_page * NVGPU_PAGE_BYTES + off;
    return NVGPU_OK;
}

int nvgpu_mem_write(UINT32 handle, UINT32 offset, const void *src, UINT32 len) {
    nv_mem_t *m = mem_lookup(handle);
    UINT32 abs = 0;
    int rc;
    if (src == 0 && len != 0u) return NVGPU_ERR_INVALID;
    rc = mem_range(m, offset, len, &abs);
    if (rc != NVGPU_OK) return rc;
    nv_copy(g_pool + abs, src, len);
    return NVGPU_OK;
}

int nvgpu_mem_read(UINT32 handle, UINT32 offset, void *dst, UINT32 len) {
    nv_mem_t *m = mem_lookup(handle);
    UINT32 abs = 0;
    int rc;
    if (dst == 0 && len != 0u) return NVGPU_ERR_INVALID;
    rc = mem_range(m, offset, len, &abs);
    if (rc != NVGPU_OK) return rc;
    nv_copy(dst, g_pool + abs, len);
    return NVGPU_OK;
}

int nvgpu_mem_fill(UINT32 handle, UINT32 offset, UINT8 value, UINT32 len) {
    nv_mem_t *m = mem_lookup(handle);
    UINT32 abs = 0, i;
    int rc = mem_range(m, offset, len, &abs);
    if (rc != NVGPU_OK) return rc;
    for (i = 0; i < len; i++) g_pool[abs + i] = value;
    return NVGPU_OK;
}

int nvgpu_mem_copy(const nvgpu_copy_desc_t *c) {
    nv_mem_t *dm, *sm;
    UINT32 dabs = 0, sabs = 0;
    int rc;
    if (c == 0) return NVGPU_ERR_INVALID;
    dm = mem_lookup(c->dst_handle);
    sm = mem_lookup(c->src_handle);
    rc = mem_range(dm, c->dst_off, c->len, &dabs);
    if (rc != NVGPU_OK) return rc;
    rc = mem_range(sm, c->src_off, c->len, &sabs);
    if (rc != NVGPU_OK) return rc;
    /* Regions may overlap inside the arena; copy bytes front to back only
     * when safe, else backwards. */
    if (dabs > sabs && dabs < sabs + c->len) {
        UINT32 i = c->len;
        while (i > 0u) {
            i--;
            g_pool[dabs + i] = g_pool[sabs + i];
        }
    } else {
        UINT32 i;
        for (i = 0; i < c->len; i++) g_pool[dabs + i] = g_pool[sabs + i];
    }
    return NVGPU_OK;
}

/* ------------------------------------------------------------- launch --- */

static int validate_kernel(const UINT32 *code, UINT32 words) {
    UINT32 pc;
    if (code == 0 || words == 0u || (words % NVK_INSN_WORDS) != 0u) {
        return NVGPU_ERR_INVALID;
    }
    if (words > 65536u) return NVGPU_ERR_INVALID;
    for (pc = 0; pc < words; pc += NVK_INSN_WORDS) {
        UINT32 w0 = code[pc];
        UINT32 op = w0 & 0xFFu;
        UINT32 imm = code[pc + 1u];
        if (op >= NVK_OP_LIMIT) return NVGPU_ERR_INVALID;
        if (op == NVK_OP_BGE || op == NVK_OP_BLT || op == NVK_OP_BEQ ||
            op == NVK_OP_BNE) {
            if ((imm % NVK_INSN_WORDS) != 0u || imm >= words) {
                return NVGPU_ERR_INVALID;
            }
        }
        if ((op == NVK_OP_SHLI || op == NVK_OP_SARI) && imm >= 32u) {
            return NVGPU_ERR_RANGE;
        }
    }
    return NVGPU_OK;
}

static int reg_index(UINT32 r) { return r < NVK_REG_COUNT; }

static int run_thread(const UINT32 *code, UINT32 words, const UINT32 *args,
                      UINT32 nargs, UINT32 tid, UINT32 total) {
    UINT32 regs[NVK_REG_COUNT];
    UINT32 i, pc = 0, steps = 0;
    for (i = 0; i < NVK_REG_COUNT; i++) regs[i] = 0u;
    for (i = 0; i < nargs; i++) regs[i] = args[i];
    while (pc < words) {
        UINT32 w0, op, rd, ra, rb;
        UINT32 imm_u;
        if (++steps > NVGPU_MAX_STEPS) return NVGPU_ERR_RANGE;
        if (pc + NVK_INSN_WORDS > words) return NVGPU_ERR_INVALID;
        w0 = code[pc];
        imm_u = code[pc + 1u];
        op = w0 & 0xFFu;
        rd = (w0 >> 8) & 0xFFu;
        ra = (w0 >> 16) & 0xFFu;
        rb = (w0 >> 24) & 0xFFu;
        pc += NVK_INSN_WORDS;
        switch (op) {
        case NVK_OP_END:
            return NVGPU_OK;
        case NVK_OP_MOVI:
            if (!reg_index(rd)) return NVGPU_ERR_INVALID;
            regs[rd] = imm_u;
            break;
        case NVK_OP_MOV:
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra];
            break;
        case NVK_OP_ADD:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] + regs[rb];
            break;
        case NVK_OP_SUB:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] - regs[rb];
            break;
        case NVK_OP_MUL:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] * regs[rb];
            break;
        case NVK_OP_MAD:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] * regs[rb] + imm_u;
            break;
        case NVK_OP_ADDI:
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] + imm_u;
            break;
        case NVK_OP_SUBI:
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] - imm_u;
            break;
        case NVK_OP_AND:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] & regs[rb];
            break;
        case NVK_OP_OR:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] | regs[rb];
            break;
        case NVK_OP_XOR:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] ^ regs[rb];
            break;
        case NVK_OP_SHL:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = (regs[rb] >= 32u) ? 0u : (regs[ra] << regs[rb]);
            break;
        case NVK_OP_SHR:
            if (!reg_index(rd) || !reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            regs[rd] = (regs[rb] >= 32u) ? 0u : (regs[ra] >> regs[rb]);
            break;
        case NVK_OP_SHLI:
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            regs[rd] = regs[ra] << imm_u;
            break;
        case NVK_OP_SARI:
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            regs[rd] = (UINT32)((INT32)regs[ra] >> imm_u);
            break;
        case NVK_OP_LDW: {
            UINT64 addr;
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            addr = (UINT64)regs[ra] + (UINT64)imm_u;
            if (addr + 4u > NVGPU_POOL_BYTES) return NVGPU_ERR_RANGE;
            regs[rd] = nv_ld32(g_pool + (UINT32)addr);
            break;
        }
        case NVK_OP_STW: {
            UINT64 addr;
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            addr = (UINT64)regs[ra] + (UINT64)imm_u;
            if (addr + 4u > NVGPU_POOL_BYTES) return NVGPU_ERR_RANGE;
            nv_st32(g_pool + (UINT32)addr, regs[rb]);
            break;
        }
        case NVK_OP_LDB: {
            UINT64 addr;
            if (!reg_index(rd) || !reg_index(ra)) return NVGPU_ERR_INVALID;
            addr = (UINT64)regs[ra] + (UINT64)imm_u;
            if (addr >= NVGPU_POOL_BYTES) return NVGPU_ERR_RANGE;
            regs[rd] = g_pool[(UINT32)addr];
            break;
        }
        case NVK_OP_STB: {
            UINT64 addr;
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            addr = (UINT64)regs[ra] + (UINT64)imm_u;
            if (addr >= NVGPU_POOL_BYTES) return NVGPU_ERR_RANGE;
            g_pool[(UINT32)addr] = (UINT8)(regs[rb] & 0xFFu);
            break;
        }
        case NVK_OP_TIDX:
            if (!reg_index(rd)) return NVGPU_ERR_INVALID;
            regs[rd] = tid;
            break;
        case NVK_OP_NTHREADS:
            if (!reg_index(rd)) return NVGPU_ERR_INVALID;
            regs[rd] = total;
            break;
        case NVK_OP_BGE:
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            if (regs[ra] >= regs[rb]) pc = imm_u;
            break;
        case NVK_OP_BLT:
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            if (regs[ra] < regs[rb]) pc = imm_u;
            break;
        case NVK_OP_BEQ:
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            if (regs[ra] == regs[rb]) pc = imm_u;
            break;
        case NVK_OP_BNE:
            if (!reg_index(ra) || !reg_index(rb)) return NVGPU_ERR_INVALID;
            if (regs[ra] != regs[rb]) pc = imm_u;
            break;
        default:
            return NVGPU_ERR_INVALID;
        }
    }
    /* Falling off the end is accepted as an implicit END. */
    return NVGPU_OK;
}

int nvgpu_launch(const nvgpu_launch_desc_t *desc) {
    const UINT32 *code;
    const UINT32 *args = 0;
    UINT64 total64;
    UINT32 total, i;
    int rc;
    if (desc == 0) return NVGPU_ERR_INVALID;
    if (desc->magic != NVGPU_LAUNCH_MAGIC || desc->flags != 0u) {
        return NVGPU_ERR_INVALID;
    }
    if (desc->grid_x == 0u || desc->grid_y == 0u || desc->block_x == 0u ||
        desc->block_y == 0u || desc->nargs > NVK_MAX_ARGS) {
        return NVGPU_ERR_RANGE;
    }
    total64 = (UINT64)desc->grid_x * desc->grid_y * desc->block_x * desc->block_y;
    if (total64 == 0u || total64 > NVGPU_MAX_THREADS) return NVGPU_ERR_RANGE;
    if (desc->kernel == 0u) return NVGPU_ERR_INVALID;
    code = (const UINT32 *)(nv_uptr)desc->kernel;
    rc = validate_kernel(code, desc->kernel_words);
    if (rc != NVGPU_OK) return rc;
    if (desc->nargs != 0u) {
        if (desc->args == 0u) return NVGPU_ERR_INVALID;
        args = (const UINT32 *)(nv_uptr)desc->args;
    }
    if (g_launch_busy) return NVGPU_ERR_BUSY;
    g_launch_busy = 1;
    total = (UINT32)total64;
    for (i = 0; i < total; i++) {
        rc = run_thread(code, desc->kernel_words, args, desc->nargs, i, total);
        if (rc != NVGPU_OK) break;
    }
    g_launch_busy = 0;
    return rc;
}

/* ----------------------------------------------------------- surfaces --- */

static nv_surface_t *surface_lookup(UINT32 handle) {
    if (handle == 0u || handle > NVGPU_SURFACE_MAX) return 0;
    if (g_surfaces[handle - 1u].used == 0u) return 0;
    return &g_surfaces[handle - 1u];
}

int nvgpu_surface_create(UINT32 width, UINT32 height) {
    UINT32 i;
    if (width == 0u || height == 0u || width > NVGPU_SURFACE_MAX_W ||
        height > NVGPU_SURFACE_MAX_H) {
        return NVGPU_ERR_RANGE;
    }
    for (i = 0; i < NVGPU_SURFACE_MAX; i++) {
        if (g_surfaces[i].used == 0u) {
            UINT32 j;
            g_surfaces[i].used = 1u;
            g_surfaces[i].w = width;
            g_surfaces[i].h = height;
            for (j = 0; j < width * height; j++) {
                g_surfaces[i].pixels[j] = NVGPU_SURFACE_CLEAR;
            }
            return (int)(i + 1u);
        }
    }
    return NVGPU_ERR_NOSPACE;
}

int nvgpu_surface_destroy(UINT32 surface) {
    nv_surface_t *s = surface_lookup(surface);
    if (s == 0) return NVGPU_ERR_INVALID;
    s->used = 0u;
    return NVGPU_OK;
}

int nvgpu_surface_clear(UINT32 surface, UINT32 argb) {
    nv_surface_t *s = surface_lookup(surface);
    UINT32 i, n;
    if (s == 0) return NVGPU_ERR_INVALID;
    n = s->w * s->h;
    for (i = 0; i < n; i++) s->pixels[i] = argb;
    return NVGPU_OK;
}

int nvgpu_surface_rect(const nvgpu_rect_t *r) {
    nv_surface_t *s;
    INT64 x0, y0, x1, y1, y, x;
    if (r == 0) return NVGPU_ERR_INVALID;
    s = surface_lookup(r->surface);
    if (s == 0) return NVGPU_ERR_INVALID;
    x0 = r->x < 0 ? 0 : r->x;
    y0 = r->y < 0 ? 0 : r->y;
    x1 = (INT64)r->x + r->w;
    y1 = (INT64)r->y + r->h;
    if (x1 > (INT64)s->w) x1 = s->w;
    if (y1 > (INT64)s->h) y1 = s->h;
    if (x0 >= x1 || y0 >= y1) return NVGPU_OK;
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            s->pixels[(UINT32)(y * s->w + x)] = r->argb;
        }
    }
    return NVGPU_OK;
}

static INT64 edge2(INT32 ax, INT32 ay, INT32 bx, INT32 by, INT64 px2, INT64 py2) {
    return ((INT64)bx * 2 - (INT64)ax * 2) * (py2 - (INT64)ay * 2) -
           ((INT64)by * 2 - (INT64)ay * 2) * (px2 - (INT64)ax * 2);
}

int nvgpu_surface_triangle(const nvgpu_triangle_t *t) {
    nv_surface_t *s;
    INT32 minx, maxx, miny, maxy, y, x;
    INT64 area;
    if (t == 0) return NVGPU_ERR_INVALID;
    s = surface_lookup(t->surface);
    if (s == 0) return NVGPU_ERR_INVALID;
    minx = t->x0 < t->x1 ? t->x0 : t->x1;
    if (t->x2 < minx) minx = t->x2;
    maxx = t->x0 > t->x1 ? t->x0 : t->x1;
    if (t->x2 > maxx) maxx = t->x2;
    miny = t->y0 < t->y1 ? t->y0 : t->y1;
    if (t->y2 < miny) miny = t->y2;
    maxy = t->y0 > t->y1 ? t->y0 : t->y1;
    if (t->y2 > maxy) maxy = t->y2;
    if (maxx < 0 || maxy < 0 || minx >= (INT32)s->w || miny >= (INT32)s->h) {
        return NVGPU_OK;
    }
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx >= (INT32)s->w) maxx = (INT32)s->w - 1;
    if (maxy >= (INT32)s->h) maxy = (INT32)s->h - 1;
    area = edge2(t->x0, t->y0, t->x1, t->y1, (INT64)t->x2 * 2 + 1,
                 (INT64)t->y2 * 2 + 1);
    if (area == 0) return NVGPU_OK;
    for (y = miny; y <= maxy; y++) {
        for (x = minx; x <= maxx; x++) {
            INT64 px2 = (INT64)x * 2 + 1;
            INT64 py2 = (INT64)y * 2 + 1;
            INT64 e0 = edge2(t->x0, t->y0, t->x1, t->y1, px2, py2);
            INT64 e1 = edge2(t->x1, t->y1, t->x2, t->y2, px2, py2);
            INT64 e2 = edge2(t->x2, t->y2, t->x0, t->y0, px2, py2);
            if ((e0 >= 0 && e1 >= 0 && e2 >= 0) ||
                (e0 <= 0 && e1 <= 0 && e2 <= 0)) {
                s->pixels[(UINT32)y * s->w + (UINT32)x] = t->argb;
            }
        }
    }
    return NVGPU_OK;
}

int nvgpu_surface_read(UINT32 surface, UINT32 x, UINT32 y, UINT32 *argb_out) {
    nv_surface_t *s = surface_lookup(surface);
    if (s == 0 || argb_out == 0) return NVGPU_ERR_INVALID;
    if (x >= s->w || y >= s->h) return NVGPU_ERR_RANGE;
    *argb_out = s->pixels[y * s->w + x];
    return NVGPU_OK;
}

/* ------------------------------------------------------- API front ends --- */

int nvgpu_cuda_launch(const nvgpu_launch_desc_t *desc) {
    return nvgpu_api_supported(NVGPU_API_CUDA) ? nvgpu_launch(desc)
                                               : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_opencl_enqueue(const nvgpu_launch_desc_t *desc) {
    return nvgpu_api_supported(NVGPU_API_OPENCL) ? nvgpu_launch(desc)
                                                  : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_vulkan_dispatch(const nvgpu_launch_desc_t *desc) {
    return nvgpu_api_supported(NVGPU_API_VULKAN) ? nvgpu_launch(desc)
                                                  : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_dx_dispatch(const nvgpu_launch_desc_t *desc) {
    return nvgpu_api_supported(NVGPU_API_DIRECTX) ? nvgpu_launch(desc)
                                                   : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_vulkan_draw_triangle(const nvgpu_triangle_t *tri) {
    return nvgpu_api_supported(NVGPU_API_VULKAN) ? nvgpu_surface_triangle(tri)
                                                  : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_dx_draw_triangle(const nvgpu_triangle_t *tri) {
    return nvgpu_api_supported(NVGPU_API_DIRECTX) ? nvgpu_surface_triangle(tri)
                                                   : NVGPU_ERR_UNSUPPORTED;
}

int nvgpu_gl_draw_triangle(const nvgpu_triangle_t *tri) {
    return nvgpu_api_supported(NVGPU_API_OPENGL) ? nvgpu_surface_triangle(tri)
                                                  : NVGPU_ERR_UNSUPPORTED;
}

/* ------------------------------------------------------------ gateway --- */

nvgpu_word nvgpu_call(int op, nvgpu_word a, nvgpu_word b, nvgpu_word c,
                      nvgpu_word d) {
    switch (op) {
    case NVGPU_OP_QUERY:
        return (nvgpu_word)nvgpu_query_info((nvgpu_info_t *)(nv_uptr)a);
    case NVGPU_OP_API_SUPPORTED:
        return (nvgpu_word)nvgpu_api_supported((nvgpu_api_t)(int)a);
    case NVGPU_OP_MEM_ALLOC:
        return (nvgpu_word)nvgpu_mem_alloc((UINT32)a);
    case NVGPU_OP_MEM_FREE:
        return (nvgpu_word)nvgpu_mem_free((UINT32)a);
    case NVGPU_OP_MEM_WRITE:
        return (nvgpu_word)nvgpu_mem_write((UINT32)a, (UINT32)b,
                                           (const void *)(nv_uptr)c, (UINT32)d);
    case NVGPU_OP_MEM_READ:
        return (nvgpu_word)nvgpu_mem_read((UINT32)a, (UINT32)b,
                                          (void *)(nv_uptr)c, (UINT32)d);
    case NVGPU_OP_MEM_FILL:
        return (nvgpu_word)nvgpu_mem_fill((UINT32)a, (UINT32)b, (UINT8)c, (UINT32)d);
    case NVGPU_OP_MEM_COPY:
        return (nvgpu_word)nvgpu_mem_copy((const nvgpu_copy_desc_t *)(nv_uptr)a);
    case NVGPU_OP_LAUNCH:
        return (nvgpu_word)nvgpu_launch((const nvgpu_launch_desc_t *)(nv_uptr)a);
    case NVGPU_OP_SURFACE_CREATE:
        return (nvgpu_word)nvgpu_surface_create((UINT32)a, (UINT32)b);
    case NVGPU_OP_SURFACE_CLEAR:
        return (nvgpu_word)nvgpu_surface_clear((UINT32)a, (UINT32)b);
    case NVGPU_OP_SURFACE_RECT:
        return (nvgpu_word)nvgpu_surface_rect((const nvgpu_rect_t *)(nv_uptr)a);
    case NVGPU_OP_SURFACE_TRIANGLE:
        return (nvgpu_word)nvgpu_surface_triangle((const nvgpu_triangle_t *)(nv_uptr)a);
    case NVGPU_OP_SURFACE_READ: {
        UINT32 px = 0;
        int rc = nvgpu_surface_read((UINT32)a, (UINT32)b, (UINT32)c, &px);
        return rc == NVGPU_OK ? (nvgpu_word)px : (nvgpu_word)rc;
    }
    case NVGPU_OP_SURFACE_DESTROY:
        return (nvgpu_word)nvgpu_surface_destroy((UINT32)a);
    default:
        return (nvgpu_word)NVGPU_ERR_UNSUPPORTED;
    }
}

#ifndef NVGPU_HOST
/* SYS_NVGPU trap entry: user pointers are copied in/out before the core
 * functions see them, exactly like the NCOpenGL gateway. */
void nvgpu_sys_call(trap_frame_t *f) {
    task_t *t = sched_current();
    int op = (int)f->rdi;
    UINT64 a = f->rsi, b = f->rdx, c = f->r10, d = f->r8;
    if (t == 0) {
        f->rax = (UINT64)(INT64)NVGPU_ERR_INVALID;
        return;
    }
    switch (op) {
    case NVGPU_OP_QUERY: {
        nvgpu_info_t info;
        int rc = nvgpu_query_info(&info);
        if (rc == NVGPU_OK &&
            user_copy(t->cr3, a, &info, sizeof(info), 1) != 0) {
            rc = NVGPU_ERR_INVALID;
        }
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_API_SUPPORTED:
        f->rax = (UINT64)nvgpu_api_supported((nvgpu_api_t)(int)a);
        return;
    case NVGPU_OP_MEM_ALLOC:
        f->rax = (UINT64)(INT64)nvgpu_mem_alloc((UINT32)a);
        return;
    case NVGPU_OP_MEM_FREE:
        f->rax = (UINT64)(INT64)nvgpu_mem_free((UINT32)a);
        return;
    case NVGPU_OP_MEM_WRITE: {
        UINT32 len = (UINT32)d, done = 0;
        UINT8 tmp[256];
        int rc = NVGPU_OK;
        while (done < len) {
            UINT32 chunk = len - done > sizeof(tmp) ? (UINT32)sizeof(tmp) : len - done;
            if (user_copy(t->cr3, c + done, tmp, chunk, 0) != 0) {
                rc = NVGPU_ERR_INVALID;
                break;
            }
            rc = nvgpu_mem_write((UINT32)a, (UINT32)b + done, tmp, chunk);
            if (rc != NVGPU_OK) break;
            done += chunk;
        }
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_MEM_READ: {
        UINT32 len = (UINT32)d, done = 0;
        UINT8 tmp[256];
        int rc = NVGPU_OK;
        while (done < len) {
            UINT32 chunk = len - done > sizeof(tmp) ? (UINT32)sizeof(tmp) : len - done;
            rc = nvgpu_mem_read((UINT32)a, (UINT32)b + done, tmp, chunk);
            if (rc != NVGPU_OK) break;
            if (user_copy(t->cr3, c + done, tmp, chunk, 1) != 0) {
                rc = NVGPU_ERR_INVALID;
                break;
            }
            done += chunk;
        }
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_MEM_FILL:
        f->rax = (UINT64)(INT64)nvgpu_mem_fill((UINT32)a, (UINT32)b, (UINT8)c, (UINT32)d);
        return;
    case NVGPU_OP_MEM_COPY: {
        nvgpu_copy_desc_t cd;
        if (user_copy(t->cr3, a, &cd, sizeof(cd), 0) != 0) {
            f->rax = (UINT64)(INT64)NVGPU_ERR_INVALID;
            return;
        }
        f->rax = (UINT64)(INT64)nvgpu_mem_copy(&cd);
        return;
    }
    case NVGPU_OP_LAUNCH: {
        nvgpu_launch_desc_t desc, local;
        UINT32 *code = 0;
        UINT32 *args = 0;
        int rc;
        if (user_copy(t->cr3, a, &desc, sizeof(desc), 0) != 0) {
            f->rax = (UINT64)(INT64)NVGPU_ERR_INVALID;
            return;
        }
        if (desc.kernel_words == 0u || desc.kernel_words > 65536u ||
            desc.nargs > NVK_MAX_ARGS) {
            f->rax = (UINT64)(INT64)NVGPU_ERR_INVALID;
            return;
        }
        code = (UINT32 *)kmalloc((UINT64)desc.kernel_words * 4u);
        if (code == 0) {
            f->rax = (UINT64)(INT64)NVGPU_ERR_NOMEM;
            return;
        }
        rc = user_copy(t->cr3, desc.kernel, code,
                       (UINT64)desc.kernel_words * 4u, 0) == 0
                 ? NVGPU_OK
                 : NVGPU_ERR_INVALID;
        if (rc == NVGPU_OK && desc.nargs != 0u) {
            args = (UINT32 *)kmalloc((UINT64)desc.nargs * 4u);
            if (args == 0) {
                rc = NVGPU_ERR_NOMEM;
            } else if (user_copy(t->cr3, desc.args, args,
                                 (UINT64)desc.nargs * 4u, 0) != 0) {
                rc = NVGPU_ERR_INVALID;
            }
        }
        if (rc == NVGPU_OK) {
            local = desc;
            local.kernel = (UINT64)(nv_uptr)code;
            local.args = (UINT64)(nv_uptr)args;
            rc = nvgpu_launch(&local);
        }
        if (args != 0) kfree(args);
        kfree(code);
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_SURFACE_CREATE:
        f->rax = (UINT64)(INT64)nvgpu_surface_create((UINT32)a, (UINT32)b);
        return;
    case NVGPU_OP_SURFACE_CLEAR:
        f->rax = (UINT64)(INT64)nvgpu_surface_clear((UINT32)a, (UINT32)b);
        return;
    case NVGPU_OP_SURFACE_RECT: {
        nvgpu_rect_t r;
        int rc = user_copy(t->cr3, a, &r, sizeof(r), 0) == 0
                     ? nvgpu_surface_rect(&r)
                     : NVGPU_ERR_INVALID;
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_SURFACE_TRIANGLE: {
        nvgpu_triangle_t tr;
        int rc = user_copy(t->cr3, a, &tr, sizeof(tr), 0) == 0
                     ? nvgpu_surface_triangle(&tr)
                     : NVGPU_ERR_INVALID;
        f->rax = (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_SURFACE_READ: {
        UINT32 px = 0;
        int rc = nvgpu_surface_read((UINT32)a, (UINT32)b, (UINT32)c, &px);
        f->rax = rc == NVGPU_OK ? (UINT64)px : (UINT64)(INT64)rc;
        return;
    }
    case NVGPU_OP_SURFACE_DESTROY:
        f->rax = (UINT64)(INT64)nvgpu_surface_destroy((UINT32)a);
        return;
    default:
        f->rax = (UINT64)(INT64)nvgpu_call(op, (nvgpu_word)a, (nvgpu_word)b,
                                            (nvgpu_word)c, (nvgpu_word)d);
        return;
    }
}
#endif
