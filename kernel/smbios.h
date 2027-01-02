/**
 * Novus OS - SMBIOS / DMI table parser (system information page).
 *
 * Pure table parser with no kernel calls: the boot stage records where the
 * firmware's SMBIOS tables live, and both the kernel and the host self-test
 * hand the mapped bytes to this module. Strings are copied into fixed-size
 * fields with leading/trailing spaces trimmed and always NUL-terminated.
 */

#ifndef NOVUS_SMBIOS_H
#define NOVUS_SMBIOS_H

#include "uefi.h"

#define SMBIOS_BIOS_VENDOR_CAP   24u
#define SMBIOS_BIOS_VERSION_CAP  24u
#define SMBIOS_BIOS_DATE_CAP     16u
#define SMBIOS_SYS_VENDOR_CAP    24u
#define SMBIOS_SYS_PRODUCT_CAP   32u
#define SMBIOS_SYS_VERSION_CAP   16u
#define SMBIOS_SYS_SERIAL_CAP    24u
#define SMBIOS_BOARD_VENDOR_CAP  24u
#define SMBIOS_BOARD_PRODUCT_CAP 32u
#define SMBIOS_BOARD_VERSION_CAP 16u
#define SMBIOS_BOARD_SERIAL_CAP  24u
#define SMBIOS_MEM_VENDOR_CAP    24u
#define SMBIOS_MEM_PART_CAP      24u

/* SMBIOS source values (also carried by the storage/page protocol). */
#define SMBIOS_SOURCE_NONE        0u
#define SMBIOS_SOURCE_LEGACY      1u /* 32-bit '_SM_' entry point */
#define SMBIOS_SOURCE_V3_ENTRY    2u /* 64-bit '_SM3_' entry point */
#define SMBIOS_SOURCE_CONFIG      3u /* UEFI config table direct table */

typedef struct {
  char   bios_vendor[SMBIOS_BIOS_VENDOR_CAP];
  char   bios_version[SMBIOS_BIOS_VERSION_CAP];
  char   bios_date[SMBIOS_BIOS_DATE_CAP];
  char   system_vendor[SMBIOS_SYS_VENDOR_CAP];
  char   system_product[SMBIOS_SYS_PRODUCT_CAP];
  char   system_version[SMBIOS_SYS_VERSION_CAP];
  char   system_serial[SMBIOS_SYS_SERIAL_CAP];
  char   board_vendor[SMBIOS_BOARD_VENDOR_CAP];
  char   board_product[SMBIOS_BOARD_PRODUCT_CAP];
  char   board_version[SMBIOS_BOARD_VERSION_CAP];
  char   board_serial[SMBIOS_BOARD_SERIAL_CAP];
  char   mem_vendor[SMBIOS_MEM_VENDOR_CAP];
  char   mem_part[SMBIOS_MEM_PART_CAP];
  UINT64 mem_size_mb;     /* first populated module, MiB */
  UINT16 mem_speed_mts;   /* first populated module speed */
  UINT8  mem_type;        /* SMBIOS Type 17 memory type code */
  UINT8  mem_modules;     /* populated Type 17 modules (saturates at 255) */
  UINT8  mem_slots;       /* Type 17 slots seen (saturates at 255) */
  UINT8  source;          /* SMBIOS_SOURCE_* */
  UINT8  smbios_major;
  UINT8  smbios_minor;
  UINT8  has_bios;
  UINT8  has_system;
  UINT8  has_board;
  UINT8  has_memory;      /* a populated Type 17 module was parsed */
} smbios_info_t;

void smbios_info_reset(smbios_info_t *out);

/* Decode one entry-point structure already mapped at `buf` (exact address).
 * `len` is the contiguous bytes available from that address. On success
 * writes the structure-table physical address, its advertised length/max
 * size (0 when unknown), the source kind and the SMBIOS version. */
int smbios_decode_entry(const UINT8 *buf, UINT32 len, UINT64 *table_phys,
                        UINT32 *table_size, UINT8 *source, UINT8 *major,
                        UINT8 *minor);

/* Scan a legacy BIOS window (0xF0000..0xFFFFF is 64 KiB) for a 16-byte
 * aligned '_SM3_' or '_SM_' entry point and decode the first valid one. */
int smbios_scan(const UINT8 *buf, UINT32 len, UINT64 *table_phys,
                UINT32 *table_size, UINT8 *source, UINT8 *major,
                UINT8 *minor);

/* Walk SMBIOS structures in `table` (at most `len` bytes). Stops cleanly at
 * type 127, the end of the buffer, or a malformed structure header/string
 * block. Returns the number of structures visited, 0 when none were valid. */
int smbios_parse_table(const UINT8 *table, UINT32 len, smbios_info_t *out);

#endif /* NOVUS_SMBIOS_H */
