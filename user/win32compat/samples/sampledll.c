/*
 * Novus OS - Win32 compatibility sample DLL.
 *
 * Linked -nostdlib -shared with an explicit DllMain so the image has no CRT
 * imports. Its export directory carries three named exports: integer add and
 * multiply, and a string getter whose returned pointer lives in the DLL's
 * read-only data section. dlltest.exe writes these bytes to the simulated C:
 * volume, loads the file through LoadLibraryA and calls all three exports;
 * that exercises kernel/pe.c's on-disk PE32+ mapping, relocation, export
 * table parsing and GetProcAddress path.
 */

__declspec(dllexport) int __cdecl dll_add(int a, int b) {
  return a + b;
}

__declspec(dllexport) int __cdecl dll_mul(int a, int b) {
  return a * b;
}

/* A pointer in read-only data forces a real DIR64 base relocation, so the
 * linker emits .reloc and the loader must relocate the image to the DLL
 * arena instead of using its 0x180000000 preferred base. */
static const char *const g_names[] __attribute__((used)) = {
    "sampledll-from-disk",
};

__declspec(dllexport) const char *__cdecl dll_name(void) {
  return g_names[0];
}

__declspec(dllexport) int __stdcall DllMain(void *module, unsigned int reason,
                                            void *reserved) {
  (void)module;
  (void)reason;
  (void)reserved;
  return 1;
}
