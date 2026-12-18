#include <stdio.h>
#include <string.h>

#define IRQ_SAVE() 0x200u
#define IRQ_RESTORE(flags) (void)(flags)
#include "../kernel/klog.c"

static shared_mem_t handoff;
static UINT32 emitted;
static char last[256];

shared_mem_t *shared_mem_get(void) { return &handoff; }
void klog_output(const char *line) {
  emitted++;
  strcpy(last, line);
}

#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "klog:%d: %s\n", __LINE__, #c); return 1; \
} } while (0)

int main(void) {
  static char snapshot[KLOG_SNAPSHOT_CAP];
  static const char *const levels[] = {
    "[emerg] event\n", "[alert] event\n", "[err] event\n",
    "[warn] event\n", "[info] event\n", "[debug] event\n",
  };
  UINT32 n;

  handoff.magic = SHARED_MEM_MAGIC;
  memcpy(handoff.boot_log, "firmware secret", 15u);
  handoff.boot_log_head = handoff.boot_log_len = 15u;
  klog_init();
  klog_puts("raw stack and path");
  CHECK(klog_public_snapshot(snapshot, sizeof(snapshot)) == 0u);
  for (UINT32 i = KLOG_EMERG; i <= KLOG_DEBUG; i++) {
    klog_emit((klog_level_t)i, "event");
    if (i < KLOG_DEBUG || CONFIG_NOVUS_LOG_DEBUG) CHECK(strcmp(last, levels[i]) == 0);
  }
  CHECK(emitted == 5u + CONFIG_NOVUS_LOG_DEBUG);
  CHECK(klog_public_version() == 5u);
  n = klog_public_snapshot(snapshot, sizeof(snapshot));
  CHECK(n == strlen(snapshot));
  CHECK(strcmp(snapshot, "[emerg] event\n[alert] event\n[err] event\n"
                         "[warn] event\n[info] event\n") == 0);
  klog_emit(KLOG_ERR, "test\n[info] forged");
  klog_emit(KLOG_ERR, "test\033[2J");
  klog_emit((klog_level_t)255, "bad level");
  CHECK(emitted == 5u + CONFIG_NOVUS_LOG_DEBUG && klog_public_version() == 5u);
  CHECK(klog_public_snapshot(snapshot, 14u) == 13u);
  CHECK(strcmp(snapshot, "[info] event\n") == 0);
  CHECK(klog_public_snapshot(snapshot, 1u) == 0u && snapshot[0] == '\0');

  for (UINT32 i = 0; i < KLOG_CAP / 10u; i++) klog_emit(KLOG_INFO, "rotate");
  n = klog_public_snapshot(snapshot, sizeof(snapshot));
  CHECK(n <= KLOG_CAP && n > KLOG_CAP - 14u && n % 14u == 0u);
  for (UINT32 i = 0; i < n; i += 14u) CHECK(memcmp(snapshot + i, "[info] rotate\n", 14u) == 0);
  CHECK(snapshot[n] == '\0');
  printf("klog levels, control bytes and complete-line rotation: PASS (debug=%d)\n", CONFIG_NOVUS_LOG_DEBUG);
  return 0;
}
