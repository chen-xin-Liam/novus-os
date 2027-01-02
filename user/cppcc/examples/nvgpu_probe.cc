// NVGPU compatibility runtime demo for cppcc (NUC target).
// Build: cppcc -I include examples/nvgpu_probe.cc -o nvgpu_probe.nuc
// The public header is integer-only so it compiles without libc or floats.
#include <nvgpu/nvgpu.h>

int main() {
    nvgpu_info_t info;
    info.abi_version = 0;
    info.vendor_id = 0;
    info.device_id = 0;
    info.arch_id = 0;
    info.api_mask = 0;
    info.backend = 0;
    info.vram_mb = 0;
    info.flags = 0;

    long rc = nvgpu_call(NVGPU_OP_QUERY, (nvgpu_word)&info, 0, 0, 0);
    if (rc != NVGPU_OK) {
        novus_write("nvgpu: no supported NVIDIA device\n", 34);
        return 1;
    }
    if (info.abi_version != NVGPU_ABI_VERSION) {
        novus_write("nvgpu: ABI mismatch\n", 20);
        return 2;
    }
    if (nvgpu_call(NVGPU_OP_API_SUPPORTED, (nvgpu_word)NVGPU_API_VULKAN, 0, 0, 0) != 1) {
        novus_write("nvgpu: Vulkan entry unavailable\n", 32);
        return 3;
    }
    if (nvgpu_call(NVGPU_OP_API_SUPPORTED, (nvgpu_word)NVGPU_API_CUDA, 0, 0, 0) != 1) {
        novus_write("nvgpu: CUDA entry unavailable\n", 30);
        return 4;
    }
    novus_write("nvgpu: RTX 5070 compatibility query ok\n", 39);
    return 0;
}
