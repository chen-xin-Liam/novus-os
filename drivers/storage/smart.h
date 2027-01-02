/**
 * Novus OS - SMART / disk health parsers.
 *
 * Pure data decoders shared by the AHCI, IDE and NVMe drivers and testable
 * on the host: ATA SMART READ DATA + READ THRESHOLDS, ATA/NVMe IDENTIFY
 * strings, and the NVMe SMART/Health Information log page (LID 0x02).
 */
#ifndef NOVUS_STORAGE_SMART_H
#define NOVUS_STORAGE_SMART_H

#include "novus/block.h"

#define SMART_ATA_ATTR_COUNT 30u
#define SMART_ATA_SECTOR_BYTES 512u
#define SMART_NVME_LOG_BYTES 512u

/* Warning thresholds for temperatures reported in Celsius. */
#define SMART_TEMP_WARN_C 60
#define SMART_TEMP_FAIL_C 70

/* Reset every field to "unknown / not valid". Strings stay empty so the
 * driver can fill model/serial after resetting and before parsing. */
void smart_reset(blk_smart_t *out);

/* Extract serial (words 10-19) and model (words 27-46) from IDENTIFY
 * DEVICE. ATA strings are byte-swapped inside each 16-bit word and padded
 * with spaces. Both outputs are always NUL-terminated. */
void smart_parse_ata_identify(const UINT16 *id, char *model, UINT32 model_cap,
                              char *serial, UINT32 serial_cap);

/* Extract serial (bytes 4-23) and model (bytes 24-63) from an NVMe
 * Identify Controller reply (direct ASCII, space padded). */
void smart_parse_nvme_identify(const UINT8 *id, char *model, UINT32 model_cap,
                               char *serial, UINT32 serial_cap);

/* Build a 256-entry attribute-ID -> threshold lookup table (zero = no
 * threshold) from a 512-byte SMART READ THRESHOLDS reply. */
void smart_parse_ata_thresholds(const UINT8 *thresholds, UINT8 *by_id);

/* Decode a 512-byte SMART READ DATA reply. `threshold_by_id` may be NULL
 * when READ THRESHOLDS failed. Model/serial already stored in `out` are
 * preserved; all telemetry fields are overwritten. */
void smart_parse_ata_data(const UINT8 *data, const UINT8 *threshold_by_id,
                          blk_smart_t *out);

/* Decode a 512-byte NVMe SMART/Health Information log page. Model/serial
 * already stored in `out` are preserved. */
void smart_parse_nvme_log(const UINT8 *log, blk_smart_t *out);

/* Fold the result of ATA SMART RETURN STATUS into `out`: `failing` != 0
 * marks the drive FAILING and sets the threshold warning bit; a healthy
 * answer upgrades an UNKNOWN snapshot to GOOD. */
void smart_apply_ata_return_status(int failing, blk_smart_t *out);

#endif
