#include <stdio.h>
#include <string.h>

#include "../kernel/hwcap.c"

#define NL 10u

static int failures;
#define CHECK(c) do { if (!(c)) { \
  fprintf(stderr, "hwcap:%d: %s\n", __LINE__, #c); failures++; } } while (0)

int main(void) {
  static char buf[HWCAP_SNAPSHOT_CAP];
  hwcap_facts_t facts;
  UINT32 n, i, len;
  char *p;
  UINT32 seen[5] = {0};
  char status[24];
  char *save;

  memset(&facts, 0, sizeof(facts));
  memset(buf, 0x7f, sizeof(buf));
  len = hwcap_build(&facts, buf, sizeof(buf));
  CHECK(len == (UINT32)strlen(buf));
  CHECK(strlen(buf) < sizeof(buf));
  CHECK(buf[strlen(buf) - 1u] == (char)NL);
  p = buf;
  save = 0;
  for (i = 0u; i < HWCAP_ITEM_COUNT; i++) {
    UINT32 id, group;
    char *line = i == 0u ? strtok_r(p, "\n", &save) : strtok_r(0, "\n", &save);

    if (line == 0) break;
    CHECK(sscanf(line, "%u|%u|%23[^|]|", &id, &group, status) == 3);
    CHECK(id == hwcap_item_at(i)->id);
    CHECK(group == hwcap_item_at(i)->group && group >= 1u && group <= 10u);
    for (n = 0u; n < 5u; n++) {
      if (strcmp(status, hwcap_status_name((UINT8)n)) == 0) seen[n]++;
    }
  }
  CHECK(i == HWCAP_ITEM_COUNT);
  CHECK(seen[0] + seen[1] + seen[2] + seen[3] + seen[4] == HWCAP_ITEM_COUNT);
  CHECK(seen[HWCAP_MISSING] > 0u && seen[HWCAP_SUPPORTED] > 0u &&
        seen[HWCAP_UNEVALUATED] > 0u);

  memset(buf, 0x7f, sizeof(buf));
  CHECK(hwcap_build(&facts, buf, 64u) > 0u);
  CHECK(buf[63] == 0);
  CHECK(hwcap_build(&facts, buf, 0u) == 0u);

  memset(&facts, 0xff, sizeof(facts));
  facts.ap_online = 8u;
  facts.ram_bytes = 64ULL * 1024u * 1024u * 1024u;
  len = hwcap_build(&facts, buf, sizeof(buf));
  CHECK(len == (UINT32)strlen(buf));
  len = (UINT32)strlen(buf);
  n = 0u;
  p = strtok_r(buf, "\n", &save);
  while (p != 0) {
    UINT32 id, group;

    if (sscanf(p, "%u|%u|%23[^|]|", &id, &group, status) == 3) {
      if (id == 101u || id == 113u || id == 313u || id == 913u) {
        CHECK(strcmp(status, "supported") == 0);
      }
      if (id == 117u || id == 118u || id == 119u) {
        CHECK(strcmp(status, "missing") == 0);
      }
      n++;
    }
    p = strtok_r(0, "\n", &save);
  }
  CHECK(n == HWCAP_ITEM_COUNT);
  CHECK(len > 3000u && len < sizeof(buf));

  if (failures == 0) printf("hwcap: %u items, status rules, truncation and text bounds PASS (%u bytes)\n",
                            HWCAP_ITEM_COUNT, len);
  return failures == 0 ? 0 : 1;
}
