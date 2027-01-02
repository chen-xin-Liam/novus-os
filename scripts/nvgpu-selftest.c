/*
 * Host regression for the NVGPU RTX 5070 compatibility runtime
 * (drivers/gpu/drm/nvgpu.c).  Build with -DNVGPU_HOST; see
 * scripts/nvgpu-selftest.sh.
 */
#include <nvgpu/nvgpu.h>
#include <stdio.h>
#include <string.h>

static int checks;
static int fails;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        fails++; \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static void emit(UINT32 *code, UINT32 *words, UINT32 op, UINT32 rd, UINT32 ra,
                 UINT32 rb, UINT32 imm) {
    UINT32 at = *words;
    code[at] = op | (rd << 8) | (ra << 16) | (rb << 24);
    code[at + 1u] = imm;
    code[at + 2u] = 0;
    code[at + 3u] = 0;
    code[at + 4u] = 0;
    *words = at + NVK_INSN_WORDS;
}

static int vector_add_kernel(UINT32 *code) {
    UINT32 n = 0;
    /* args: r0=len, r1=a_addr, r2=b_addr, r3=out_addr */
    emit(code, &n, NVK_OP_TIDX, 4, 0, 0, 0);
    emit(code, &n, NVK_OP_BGE, 0, 4, 0, 45);      /* tid >= len -> END (pc 45) */
    emit(code, &n, NVK_OP_SHLI, 5, 4, 0, 2);      /* r5 = tid * 4 */
    emit(code, &n, NVK_OP_ADD, 6, 1, 5, 0);
    emit(code, &n, NVK_OP_LDW, 7, 6, 0, 0);
    emit(code, &n, NVK_OP_ADD, 8, 2, 5, 0);
    emit(code, &n, NVK_OP_LDW, 9, 8, 0, 0);
    emit(code, &n, NVK_OP_ADD, 10, 7, 9, 0);
    emit(code, &n, NVK_OP_ADD, 11, 3, 5, 0);
    emit(code, &n, NVK_OP_STW, 0, 11, 10, 0);
    emit(code, &n, NVK_OP_END, 0, 0, 0, 0);
    return (int)n;
}

static int test_query(void) {
    nvgpu_info_t info;
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    CHECK(nvgpu_query_info(&info) == NVGPU_OK);
    CHECK(info.abi_version == NVGPU_ABI_VERSION);
    CHECK(info.vendor_id == NVGPU_VENDOR_NVIDIA);
    CHECK(info.device_id == NVGPU_DEVICE_RTX5070);
    CHECK(info.arch_id == NVGPU_ARCH_BLACKWELL_GB205);
    CHECK(info.vram_mb == 12288u);
    CHECK(info.api_mask == NVGPU_API_BIT_ALL);
    CHECK(info.backend == NVGPU_BACKEND_SOFTWARE);
    CHECK((info.flags & NVGPU_FLAG_RTX5070) != 0u);
    CHECK((info.flags & NVGPU_FLAG_NVIDIA_GPU) != 0u);
    CHECK((info.flags & NVGPU_FLAG_GSP_REQUIRED) != 0u);
    CHECK((info.flags & NVGPU_FLAG_MMIO_MAPPED) != 0u);
    CHECK(strstr(info.name, "RTX 5070") != 0);
    CHECK(strstr(info.name, "GB205") != 0);
    CHECK(strcmp(info.driver, "nvgpu-ngcr") == 0);
    CHECK(strstr(info.detail, "GSP") != 0);
    CHECK(nvgpu_api_supported(NVGPU_API_VULKAN) == 1);
    CHECK(nvgpu_api_supported(NVGPU_API_CUDA) == 1);
    CHECK(nvgpu_api_supported(NVGPU_API_OPENGL) == 1);
    CHECK(nvgpu_api_supported(NVGPU_API_OPENCL) == 1);
    CHECK(nvgpu_api_supported(NVGPU_API_DIRECTX) == 1);
    CHECK(strcmp(nvgpu_api_name(NVGPU_API_VULKAN), "Vulkan") == 0);
    CHECK(strcmp(nvgpu_api_name(NVGPU_API_CUDA), "CUDA") == 0);

    /* RTX 5070 Ti / 5080 / 5090 SKUs are classified as Blackwell too. */
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070TI, 1);
    CHECK(nvgpu_query_info(&info) == NVGPU_OK);
    CHECK(info.arch_id == NVGPU_ARCH_BLACKWELL_GB203);
    CHECK(info.vram_mb == 16384u);
    CHECK((info.flags & NVGPU_FLAG_RTX5070) == 0u);

    /* A machine with only Intel graphics has no NVGPU device. */
    nvgpu_host_set_device(0x8086u, 0x9A49u, 1);
    CHECK(nvgpu_query_info(&info) == NVGPU_ERR_NO_DEVICE);
    CHECK(nvgpu_api_supported(NVGPU_API_VULKAN) == 0);
    CHECK(nvgpu_api_supported(NVGPU_API_CUDA) == 0);

    /* Non-NVIDIA vendor: launch front ends refuse cleanly. */
    {
        nvgpu_launch_desc_t d;
        memset(&d, 0, sizeof(d));
        d.magic = NVGPU_LAUNCH_MAGIC;
        CHECK(nvgpu_cuda_launch(&d) == NVGPU_ERR_UNSUPPORTED);
    }
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    return 0;
}

static int test_memory(void) {
    UINT32 in[8];
    UINT32 out[8];
    UINT8 bytes[16];
    nvgpu_copy_desc_t cp;
    UINT32 i, addr1 = 0, addr2 = 0, sz = 0;
    int a = nvgpu_mem_alloc(64);
    int b = nvgpu_mem_alloc(64);
    CHECK(a > 0);
    CHECK(b > 0);
    CHECK(nvgpu_mem_size((UINT32)a, &sz) == NVGPU_OK && sz == 64u);
    CHECK(nvgpu_mem_addr((UINT32)a, &addr1) == NVGPU_OK);
    CHECK(nvgpu_mem_addr((UINT32)b, &addr2) == NVGPU_OK);
    CHECK(addr1 != addr2);
    for (i = 0; i < 8u; i++) in[i] = 1000u + i;
    CHECK(nvgpu_mem_write((UINT32)a, 0, in, (UINT32)sizeof(in)) == NVGPU_OK);
    CHECK(nvgpu_mem_read((UINT32)a, 0, out, (UINT32)sizeof(out)) == NVGPU_OK);
    CHECK(memcmp(in, out, sizeof(in)) == 0);
    CHECK(nvgpu_mem_write((UINT32)a, 60, in, 8) == NVGPU_ERR_RANGE);
    CHECK(nvgpu_mem_read((UINT32)a, 64, out, 4) == NVGPU_ERR_RANGE);
    CHECK(nvgpu_mem_read((UINT32)b, 0, bytes, 16) == NVGPU_OK);
    CHECK(nvgpu_mem_fill((UINT32)b, 0, 0xAB, 16) == NVGPU_OK);
    CHECK(nvgpu_mem_read((UINT32)b, 0, bytes, 16) == NVGPU_OK);
    for (i = 0; i < 16u; i++) CHECK(bytes[i] == 0xABu);
    cp.dst_handle = (UINT32)a;
    cp.dst_off = 32;
    cp.src_handle = (UINT32)b;
    cp.src_off = 0;
    cp.len = 16;
    CHECK(nvgpu_mem_copy(&cp) == NVGPU_OK);
    CHECK(nvgpu_mem_read((UINT32)a, 32, bytes, 16) == NVGPU_OK);
    for (i = 0; i < 16u; i++) CHECK(bytes[i] == 0xABu);
    cp.len = 33;
    CHECK(nvgpu_mem_copy(&cp) == NVGPU_ERR_RANGE);
    CHECK(nvgpu_mem_free((UINT32)a) == NVGPU_OK);
    CHECK(nvgpu_mem_free((UINT32)a) == NVGPU_ERR_INVALID);
    CHECK(nvgpu_mem_read((UINT32)a, 0, out, 4) == NVGPU_ERR_INVALID);
    CHECK(nvgpu_mem_alloc(0) == NVGPU_ERR_NOSPACE);
    CHECK(nvgpu_mem_alloc(1024u * 1024u + 1u) == NVGPU_ERR_NOSPACE);
    CHECK(nvgpu_mem_free((UINT32)b) == NVGPU_OK);
    return 0;
}

static int test_compute(void) {
    UINT32 code[64];
    UINT32 words = (UINT32)vector_add_kernel(code);
    int ha, hb, ho, rc;
    UINT32 i;
    UINT32 args[4];
    UINT32 out[8];
    UINT32 a[8], b[8];
    nvgpu_launch_desc_t d;
    int ah;

    ha = nvgpu_mem_alloc(64);
    hb = nvgpu_mem_alloc(64);
    ho = nvgpu_mem_alloc(64);
    CHECK(ha > 0 && hb > 0 && ho > 0);
    for (i = 0; i < 8u; i++) {
        a[i] = i;
        b[i] = 100u + i;
    }
    CHECK(nvgpu_mem_write((UINT32)ha, 0, a, sizeof(a)) == NVGPU_OK);
    CHECK(nvgpu_mem_write((UINT32)hb, 0, b, sizeof(b)) == NVGPU_OK);
    args[0] = 8u;
    nvgpu_mem_addr((UINT32)ha, &args[1]);
    nvgpu_mem_addr((UINT32)hb, &args[2]);
    nvgpu_mem_addr((UINT32)ho, &args[3]);
    memset(&d, 0, sizeof(d));
    d.magic = NVGPU_LAUNCH_MAGIC;
    d.kernel = (UINT64)(uintptr_t)code;
    d.kernel_words = words;
    d.nargs = 4u;
    d.args = (UINT64)(uintptr_t)args;
    d.grid_x = 2;
    d.grid_y = 1;
    d.block_x = 4;
    d.block_y = 1;

    rc = nvgpu_launch(&d);
    CHECK(rc == NVGPU_OK);
    CHECK(nvgpu_mem_read((UINT32)ho, 0, out, sizeof(out)) == NVGPU_OK);
    for (i = 0; i < 8u; i++) CHECK(out[i] == 100u + 2u * i);

    /* Every API front end actually executes the same kernel. */
    {
        const char *names[4] = {"cuda", "opencl", "vulkan", "dx"};
        int n;
        for (n = 0; n < 4; n++) {
            CHECK(nvgpu_mem_fill((UINT32)ho, 0, 0, 64) == NVGPU_OK);
            switch (n) {
            case 0: rc = nvgpu_cuda_launch(&d); break;
            case 1: rc = nvgpu_opencl_enqueue(&d); break;
            case 2: rc = nvgpu_vulkan_dispatch(&d); break;
            default: rc = nvgpu_dx_dispatch(&d); break;
            }
            CHECK(rc == NVGPU_OK);
            CHECK(nvgpu_mem_read((UINT32)ho, 0, out, sizeof(out)) == NVGPU_OK);
            for (i = 0; i < 8u; i++) CHECK(out[i] == 100u + 2u * i);
            (void)names;
        }
    }

    /* Out-of-bounds store in a kernel fails the launch instead of writing
     * outside the arena. */
    {
        UINT32 bad[64];
        UINT32 nw = 0;
        nvgpu_launch_desc_t bd;
        emit(bad, &nw, NVK_OP_MOVI, 0, 0, 0, 0xFFFFFFF0u);
        emit(bad, &nw, NVK_OP_MOVI, 1, 0, 0, 7u);
        emit(bad, &nw, NVK_OP_STW, 0, 0, 1, 0);
        emit(bad, &nw, NVK_OP_END, 0, 0, 0, 0);
        memset(&bd, 0, sizeof(bd));
        bd.magic = NVGPU_LAUNCH_MAGIC;
        bd.kernel = (UINT64)(uintptr_t)bad;
        bd.kernel_words = nw;
        bd.grid_x = bd.grid_y = bd.block_x = bd.block_y = 1;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_RANGE);
    }

    /* Malformed bytecode and invalid grids fail closed. */
    {
        UINT32 bad[16];
        nvgpu_launch_desc_t bd = d;
        memset(bad, 0, sizeof(bad));
        bad[0] = 0xFEu;   /* unknown opcode */
        bd.kernel = (UINT64)(uintptr_t)bad;
        bd.kernel_words = NVK_INSN_WORDS;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_INVALID);
        bd = d;
        bd.grid_x = 0;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_RANGE);
        bd = d;
        bd.grid_x = 100000;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_RANGE);
        bd = d;
        bd.magic = 0;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_INVALID);
        bd = d;
        bd.kernel_words = 7;   /* not a multiple of 5 */
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_INVALID);
        bd = d;
        bd.nargs = 9;
        CHECK(nvgpu_launch(&bd) == NVGPU_ERR_RANGE);
    }

    /* MEM_COPY overlapping regions and gateway opcodes. */
    {
        UINT32 a0 = 0;
        nvgpu_copy_desc_t cp;
        CHECK(nvgpu_mem_addr((UINT32)ha, &a0) == NVGPU_OK);
        cp.dst_handle = (UINT32)ha;
        cp.dst_off = 4;
        cp.src_handle = (UINT32)ha;
        cp.src_off = 0;
        cp.len = 8;
        CHECK(nvgpu_mem_copy(&cp) == NVGPU_OK);
        CHECK(nvgpu_mem_read((UINT32)ha, 0, out, 12) == NVGPU_OK);
        CHECK(out[1] == 0u && out[2] == 1u);
        CHECK(nvgpu_call(NVGPU_OP_API_SUPPORTED, NVGPU_API_CUDA, 0, 0, 0) == 1);
        ah = nvgpu_call(NVGPU_OP_MEM_ALLOC, 64, 0, 0, 0);
        CHECK(ah > 0);
        CHECK(nvgpu_call(NVGPU_OP_MEM_FILL, ah, 0, 0x5A, 64) == 0);
        {
            UINT8 tmp[4];
            CHECK(nvgpu_call(NVGPU_OP_MEM_READ, ah, 0, (nvgpu_word)(uintptr_t)tmp, 4) == 0);
            CHECK(tmp[0] == 0x5A && tmp[3] == 0x5A);
        }
        CHECK(nvgpu_call(NVGPU_OP_MEM_FREE, ah, 0, 0, 0) == 0);
    }
    CHECK(nvgpu_mem_free((UINT32)ha) == NVGPU_OK);
    CHECK(nvgpu_mem_free((UINT32)hb) == NVGPU_OK);
    CHECK(nvgpu_mem_free((UINT32)ho) == NVGPU_OK);
    return 0;
}

static int test_graphics(void) {
    int s, s2;
    UINT32 px = 0;
    nvgpu_triangle_t tri;
    nvgpu_rect_t rect;

    s = nvgpu_surface_create(64, 48);
    CHECK(s > 0);
    CHECK(nvgpu_surface_clear((UINT32)s, 0xFF102030u) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 0, 0, &px) == NVGPU_OK && px == 0xFF102030u);
    rect.surface = (UINT32)s;
    rect.x = -5;
    rect.y = 4;
    rect.w = 20;
    rect.h = 10;
    rect.argb = 0xFF00FF00u;
    CHECK(nvgpu_surface_rect(&rect) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 0, 4, &px) == NVGPU_OK && px == 0xFF00FF00u);
    CHECK(nvgpu_surface_read((UINT32)s, 14, 13, &px) == NVGPU_OK && px == 0xFF00FF00u);
    CHECK(nvgpu_surface_read((UINT32)s, 15, 13, &px) == NVGPU_OK && px == 0xFF102030u);
    CHECK(nvgpu_surface_rect(0) == NVGPU_ERR_INVALID);

    tri.surface = (UINT32)s;
    tri.x0 = 0; tri.y0 = 0;
    tri.x1 = 20; tri.y1 = 0;
    tri.x2 = 0; tri.y2 = 20;
    tri.argb = 0xFFFF0000u;
    CHECK(nvgpu_surface_triangle(&tri) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 1, 1, &px) == NVGPU_OK && px == 0xFFFF0000u);
    CHECK(nvgpu_surface_read((UINT32)s, 18, 18, &px) == NVGPU_OK && px == 0xFF102030u);
    CHECK(nvgpu_surface_read((UINT32)s, 64, 0, &px) == NVGPU_ERR_RANGE);

    /* Vulkan / DirectX / OpenGL compatibility front ends all rasterise. */
    CHECK(nvgpu_surface_clear((UINT32)s, 0u) == NVGPU_OK);
    tri.argb = 0xFF0000FFu;
    CHECK(nvgpu_vulkan_draw_triangle(&tri) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 2, 2, &px) == NVGPU_OK && px == 0xFF0000FFu);
    CHECK(nvgpu_surface_clear((UINT32)s, 0u) == NVGPU_OK);
    tri.argb = 0xFF00FFFFu;
    CHECK(nvgpu_dx_draw_triangle(&tri) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 2, 2, &px) == NVGPU_OK && px == 0xFF00FFFFu);
    CHECK(nvgpu_surface_clear((UINT32)s, 0u) == NVGPU_OK);
    tri.argb = 0xFFFFFF00u;
    CHECK(nvgpu_gl_draw_triangle(&tri) == NVGPU_OK);
    CHECK(nvgpu_surface_read((UINT32)s, 2, 2, &px) == NVGPU_OK && px == 0xFFFFFF00u);

    /* Gateway surface ops. */
    s2 = (int)nvgpu_call(NVGPU_OP_SURFACE_CREATE, 16, 16, 0, 0);
    CHECK(s2 > 0);
    CHECK(nvgpu_call(NVGPU_OP_SURFACE_CLEAR, (UINT32)s2, 0xFF010203u, 0, 0) == 0);
    CHECK((UINT32)nvgpu_call(NVGPU_OP_SURFACE_READ, (UINT32)s2, 3, 4, 0) == 0xFF010203u);
    CHECK(nvgpu_call(NVGPU_OP_SURFACE_DESTROY, (UINT32)s2, 0, 0, 0) == 0);
    CHECK(nvgpu_surface_read((UINT32)s2, 0, 0, &px) == NVGPU_ERR_INVALID);

    CHECK(nvgpu_surface_create(0, 10) == NVGPU_ERR_RANGE);
    CHECK(nvgpu_surface_create(300, 10) == NVGPU_ERR_RANGE);
    CHECK(nvgpu_surface_destroy((UINT32)s) == NVGPU_OK);
    CHECK(nvgpu_surface_clear((UINT32)s, 0) == NVGPU_ERR_INVALID);
    return 0;
}

int main(void) {
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    test_query();
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    test_memory();
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    test_compute();
    nvgpu_host_set_device(NVGPU_VENDOR_NVIDIA, NVGPU_DEVICE_RTX5070, 1);
    test_graphics();
    printf("nvgpu-selftest: %d checks, %d failures, %d PASS\n",
           checks, fails, checks - fails);
    return fails ? 1 : 0;
}
