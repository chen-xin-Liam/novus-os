/* Host self-test for kernel/smbios.c and the sysinfo 0x0337 page layout. */
#include <stdio.h>
#include <string.h>

#include "uefi.h"
#include "smbios.h"
#include "sysinfo.h"

static int checks;
static int failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

static UINT8  tbl[1024];
static UINT32 tlen;

static void put16(UINT8 *p, UINT32 off, UINT16 v) {
  p[off] = (UINT8)(v & 0xFFu);
  p[off + 1u] = (UINT8)(v >> 8);
}

static void put32(UINT8 *p, UINT32 off, UINT32 v) {
  p[off] = (UINT8)(v & 0xFFu);
  p[off + 1u] = (UINT8)((v >> 8) & 0xFFu);
  p[off + 2u] = (UINT8)((v >> 16) & 0xFFu);
  p[off + 3u] = (UINT8)((v >> 24) & 0xFFu);
}

static void put64(UINT8 *p, UINT32 off, UINT64 v) {
  UINT32 i;
  for (i = 0u; i < 8u; i++) {
    p[off + i] = (UINT8)((v >> (8u * i)) & 0xFFu);
  }
}

static void fix_checksum(UINT8 *p, UINT32 len, UINT32 off) {
  UINT8 sum = 0u;
  UINT32 i;
  p[off] = 0u;
  for (i = 0u; i < len; i++) {
    sum = (UINT8)(sum + p[i]);
  }
  p[off] = (UINT8)(0u - sum);
}

static void tbl_reset(void) {
  memset(tbl, 0, sizeof(tbl));
  tlen = 0u;
}

static UINT32 add_struct(UINT8 type, const UINT8 *fmt, UINT32 flen,
                         const char *const *strs, UINT32 nstr) {
  UINT32 start = tlen;
  UINT32 i;

  tbl[tlen++] = type;
  tbl[tlen++] = (UINT8)flen;
  for (i = 2u; i < flen; i++) {
    tbl[tlen++] = fmt[i];
  }
  if (nstr == 0u) {
    tbl[tlen++] = 0u;
    tbl[tlen++] = 0u;
    return start;
  }
  for (i = 0u; i < nstr; i++) {
    const char *s = strs[i];
    while (*s != '\0') {
      tbl[tlen++] = (UINT8)*s++;
    }
    tbl[tlen++] = 0u;
  }
  tbl[tlen++] = 0u;
  return start;
}

static void fill_dir_fmt(UINT8 *f, UINT32 flen, UINT8 i_vendor, UINT8 i_product,
                         UINT8 i_version, UINT8 i_serial, UINT8 i_date) {
  memset(f, 0, 64u);
  f[1] = (UINT8)flen;
  f[4] = i_vendor;
  f[5] = i_product;
  f[6] = i_version;
  f[7] = i_serial;
  f[8] = i_date;
}

int main(void) {
  UINT64 phys = 0u;
  UINT32 size = 0u;
  UINT8 source = 0u;
  UINT8 major = 0u;
  UINT8 minor = 0u;
  UINT8 entry[64];
  UINT8 scanbuf[1024];
  UINT8 f[64];
  smbios_info_t info;

  /* Protocol layout shipped to user space. */
  CHECK(sizeof(sysinfo_sysdetail_req_t) == 8u);
  CHECK(sizeof(sysinfo_sysdetail_rsp_t) == 128u);
  CHECK(sizeof(sysinfo_sysdetail_cpu_t) == 112u);
  CHECK(sizeof(sysinfo_sysdetail_board_t) == 112u);
  CHECK(sizeof(sysinfo_sysdetail_gpu_t) == 112u);
  CHECK(sizeof(sysinfo_sysdetail_mem_t) == 112u);
  CHECK(sizeof(sysinfo_sysdetail_fw_t) == 112u);
  CHECK(sizeof(sysinfo_sysdetail_os_t) == 112u);
  CHECK(SYSINFO_REQ_SYSDETAIL == 0x0337u);
  CHECK(SYSINFO_RSP_SYSDETAIL == 0x0338u);
  CHECK(SYSINFO_SYSDETAIL_PAGES == 6u);
  CHECK(SYSINFO_SYSDETAIL_DATA == 112u);

  /* SMBIOS 3.x entry point. */
  memset(entry, 0, sizeof(entry));
  memcpy(entry, "_SM3_", 5u);
  entry[6] = 0x18u;
  entry[7] = 3u;
  entry[8] = 5u;
  entry[10] = 1u;
  put32(entry, 12u, 256u);
  put64(entry, 16u, 0x123456789ABCu);
  fix_checksum(entry, 0x18u, 5u);
  CHECK(smbios_decode_entry(entry, 0x18u, &phys, &size, &source, &major, &minor) == 0);
  CHECK(phys == 0x123456789ABCu);
  CHECK(size == 256u);
  CHECK(source == SMBIOS_SOURCE_V3_ENTRY);
  CHECK(major == 3u && minor == 5u);
  CHECK(smbios_decode_entry(entry, 0x17u, &phys, &size, &source, &major, &minor) == -1);
  entry[5] ^= 0x01u;
  CHECK(smbios_decode_entry(entry, 0x18u, &phys, &size, &source, &major, &minor) == -1);
  fix_checksum(entry, 0x18u, 5u);
  put64(entry, 16u, 0u);
  fix_checksum(entry, 0x18u, 5u);
  CHECK(smbios_decode_entry(entry, 0x18u, &phys, &size, &source, &major, &minor) == -1);

  /* Legacy 32-bit '_SM_' entry point. */
  memset(entry, 0, sizeof(entry));
  memcpy(entry, "_SM_", 4u);
  entry[5] = 0x1Fu;
  entry[6] = 2u;
  entry[7] = 8u;
  put16(entry, 0x11u, 0x200u);
  put32(entry, 0x13u, 0xE0000u);
  fix_checksum(entry, 0x1Fu, 4u);
  CHECK(smbios_decode_entry(entry, 0x1Fu, &phys, &size, &source, &major, &minor) == 0);
  CHECK(phys == 0xE0000u);
  CHECK(size == 0x200u);
  CHECK(source == SMBIOS_SOURCE_LEGACY);
  CHECK(major == 2u && minor == 8u);
  CHECK(smbios_decode_entry(entry, 0x1Eu, &phys, &size, &source, &major, &minor) == -1);
  /* Neutralise the table address to prove it is rejected. */
  memset(entry + 0x13u, 0, 4u);
  fix_checksum(entry, 0x1Fu, 4u);
  CHECK(smbios_decode_entry(entry, 0x1Fu, &phys, &size, &source, &major, &minor) == -1);

  /* Scan skips a corrupt anchor and finds a valid entry later in the window. */
  memset(scanbuf, 0, sizeof(scanbuf));
  memcpy(scanbuf + 0x80u, "_SM3_", 5u);
  scanbuf[0x80u + 5u] = 0x7Fu; /* bad checksum */
  memcpy(scanbuf + 0x100u, "_SM_", 4u);
  scanbuf[0x100u + 5u] = 0x1Fu;
  scanbuf[0x100u + 6u] = 2u;
  scanbuf[0x100u + 7u] = 7u;
  put16(scanbuf, 0x100u + 0x11u, 0x180u);
  put32(scanbuf, 0x100u + 0x13u, 0xE8000u);
  fix_checksum(scanbuf + 0x100u, 0x1Fu, 4u);
  CHECK(smbios_scan(scanbuf, (UINT32)sizeof(scanbuf), &phys, &size, &source, &major, &minor) == 0);
  CHECK(phys == 0xE8000u);
  CHECK(size == 0x180u);
  CHECK(source == SMBIOS_SOURCE_LEGACY);
  CHECK(major == 2u && minor == 7u);
  CHECK(smbios_scan(scanbuf, 0x100u, &phys, &size, &source, &major, &minor) == -1);
  CHECK(smbios_scan(0, 64u, &phys, &size, &source, &major, &minor) == -1);
  memset(scanbuf, 0, sizeof(scanbuf));
  CHECK(smbios_scan(scanbuf, (UINT32)sizeof(scanbuf), &phys, &size, &source, &major, &minor) == -1);

  /* Full structure table: Type 0, 1, 2, two Type 17 (one empty), Type 127. */
  tbl_reset();
  fill_dir_fmt(f, 0x12u, 1u, 2u, 0u, 0u, 3u);
  {
    static const char *const s0[] = { "  Novus BIOS  ", "v1.2\t3 ", "01/02/2027" };
    add_struct(0u, f, 0x12u, s0, 3u);
  }
  fill_dir_fmt(f, 0x1Bu, 1u, 2u, 3u, 4u, 0u);
  {
    static const char *const s1[] = { " Novus Systems ", "NovusBook 16", "Rev A", "SN-001" };
    add_struct(1u, f, 0x1Bu, s1, 4u);
  }
  fill_dir_fmt(f, 0x0Fu, 1u, 2u, 3u, 4u, 0u);
  {
    static const char *const s2[] = { "NovusBoard", "NB-2027", "1.0", "BSN-42" };
    add_struct(2u, f, 0x0Fu, s2, 4u);
  }
  memset(f, 0, sizeof(f));
  f[1] = 0x28u;
  put16(f, 0x0Cu, 8192u);
  f[0x12u] = 0x1Au; /* DDR4 */
  put16(f, 0x15u, 3200u);
  f[0x17u] = 1u;
  f[0x1Au] = 2u;
  put16(f, 0x20u, 2666u);
  {
    static const char *const s17[] = { "  Kingston  ", "KF432C16BB-16" };
    add_struct(17u, f, 0x28u, s17, 2u);
  }
  memset(f, 0, sizeof(f));
  f[1] = 0x28u;
  put16(f, 0x0Cu, 0u); /* empty slot */
  f[0x12u] = 0x1Du;
  add_struct(17u, f, 0x28u, 0, 0u);
  memset(f, 0, sizeof(f));
  f[1] = 0x04u;
  add_struct(127u, f, 0x04u, 0, 0u);

  smbios_info_reset(&info);
  CHECK(info.has_bios == 0u && info.mem_modules == 0u);
  CHECK(smbios_parse_table(tbl, tlen, &info) == 6);
  CHECK(info.has_bios == 1u && info.has_system == 1u && info.has_board == 1u && info.has_memory == 1u);
  CHECK(strcmp(info.bios_vendor, "Novus BIOS") == 0);
  CHECK(strcmp(info.bios_version, "v1.2 3") == 0);
  CHECK(strcmp(info.bios_date, "01/02/2027") == 0);
  CHECK(strcmp(info.system_vendor, "Novus Systems") == 0);
  CHECK(strcmp(info.system_product, "NovusBook 16") == 0);
  CHECK(strcmp(info.system_version, "Rev A") == 0);
  CHECK(strcmp(info.system_serial, "SN-001") == 0);
  CHECK(strcmp(info.board_vendor, "NovusBoard") == 0);
  CHECK(strcmp(info.board_product, "NB-2027") == 0);
  CHECK(strcmp(info.board_version, "1.0") == 0);
  CHECK(strcmp(info.board_serial, "BSN-42") == 0);
  CHECK(info.mem_size_mb == 8192u);
  CHECK(info.mem_type == 0x1Au);
  CHECK(info.mem_speed_mts == 3200u);
  CHECK(info.mem_modules == 1u);
  CHECK(info.mem_slots == 2u);
  CHECK(strcmp(info.mem_vendor, "Kingston") == 0);
  CHECK(strcmp(info.mem_part, "KF432C16BB-16") == 0);
  /* Truncated table must stop without touching past the buffer. */
  CHECK(smbios_parse_table(tbl, 3u, &info) == 0);
  CHECK(smbios_parse_table(0, tlen, &info) == 0);
  CHECK(smbios_parse_table(tbl, tlen, 0) == 0);

  /* Extended size (0xFFFF + dword at 0x1C) and configured-speed fallback. */
  tbl_reset();
  memset(f, 0, sizeof(f));
  f[1] = 0x28u;
  put16(f, 0x0Cu, 0xFFFFu);
  f[0x12u] = 0x22u; /* DDR5 */
  put16(f, 0x15u, 0u); /* speed unknown */
  put32(f, 0x1Cu, 16384u);
  put16(f, 0x20u, 4800u);
  f[0x17u] = 1u;
  f[0x1Au] = 2u;
  {
    static const char *const s17[] = { "Crucial", "CT16G" };
    add_struct(17u, f, 0x28u, s17, 2u);
  }
  memset(f, 0, sizeof(f));
  f[1] = 0x04u;
  add_struct(127u, f, 0x04u, 0, 0u);
  smbios_info_reset(&info);
  CHECK(smbios_parse_table(tbl, tlen, &info) == 2);
  CHECK(info.has_memory == 1u);
  CHECK(info.mem_size_mb == 16384u);
  CHECK(info.mem_type == 0x22u);
  CHECK(info.mem_speed_mts == 4800u);
  CHECK(info.mem_modules == 1u && info.mem_slots == 1u);
  CHECK(strcmp(info.mem_vendor, "Crucial") == 0);
  CHECK(strcmp(info.mem_part, "CT16G") == 0);

  /* Out-of-range string index, over-long string cap, and truncated terminator. */
  tbl_reset();
  memset(f, 0, sizeof(f));
  f[1] = 0x09u;
  f[4] = 99u;
  f[5] = 1u;
  {
    static const char *const s0[] = {
      "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    };
    add_struct(0u, f, 0x09u, s0, 1u);
  }
  smbios_info_reset(&info);
  CHECK(smbios_parse_table(tbl, tlen, &info) == 1);
  CHECK(info.has_bios == 1u);
  CHECK(info.bios_vendor[0] == '\0');
  CHECK(strlen(info.bios_version) == SMBIOS_BIOS_VERSION_CAP - 1u);
  CHECK(info.bios_version[SMBIOS_BIOS_VERSION_CAP - 1u] == '\0');
  CHECK(info.bios_date[0] == '\0');

  printf("%d checks, %d failures\n", checks, failures);
  return failures != 0 ? 1 : 0;
}
