#include <stdio.h>

/* mingw's <stdio.h> defines SYS_OPEN; kernel/svc.h uses the same name for the
 * open syscall number, and the scheduler includes it. The C library's macro
 * is not used here. */
#undef SYS_OPEN

#include "../kernel/sched.c"

void kputs(const char *text) { fputs(text, stdout); }

int main(void) {
  return sched_selftest() ? 0 : 1;
}