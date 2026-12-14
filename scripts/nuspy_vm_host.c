/* nus-python host runner: load one flat code blob and execute it on the real
 * C VM (arena.c + obj.c + gc.c + vm.c compiled for the host).
 *
 * Usage: nuspy_vm_host <file.npy>
 *   exit 0  -> VM returned 0
 *   exit 1  -> load/exec failure (message on stderr)
 *
 * print() is captured by overriding the weak py_out_write hook, so the
 * program's stdout is exactly what bi_print emitted.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

#include "py.h"

static uint8_t g_buf[65536];

int64_t py_out_write(const uint8_t *buf, uint64_t len) {
    if (buf && len) fwrite(buf, 1, (size_t)len, stdout);
    return (int64_t)len;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <file.npy>\n", argv[0]);
        return 2;
    }
    /* Program output is byte-exact: without this the CRT rewrites every '\n'
     * into "\r\n" and every expectation file mismatches on Windows only. */
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    size_t n = fread(g_buf, 1, sizeof(g_buf), f);
    fclose(f);
    if (n < 12) {
        fprintf(stderr, "blob too short: %zu bytes\n", n);
        return 1;
    }

    py_vm_init();
    int32_t rc = py_vm_exec_blob(g_buf, (uint32_t)n, 0);
    fflush(stdout);
    if (rc != 0) {
        fprintf(stderr, "vm rc=%d\n", (int)rc);
        return 1;
    }
    return 0;
}