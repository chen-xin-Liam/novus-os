/* Novus OS - SMART parser host regression. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../drivers/storage/smart.h"

static UINT32 checks;

#define CHECK(cond) do {                                                     \
  checks++;                                                                  \
  if (!(cond)) {                                                             \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);                  \
    exit(1);                                                                 \
  }                                                                          \
} while (0)

static void put_attr(UINT8 *data, UINT32 slot, UINT8 id, UINT16 flags,
                     UINT8 value, UINT8 worst, UINT64 raw) {
  UINT32 off = 2u + slot * 12u;
  UINT32 b;

  data[off] = id;
  data[off + 1u] = (UINT8)(flags & 0xFFu);
  data[off + 2u] = (UINT8)(flags >> 8);
  data[off + 3u] = value;
  data[off + 4u] = worst;
  for (b = 0; b < 6u; b++) {
    data[off + 5u + b] = (UINT8)((raw >> (b * 8u)) & 0xFFu);
  }
}

static void put_ata_string(UINT16 *id, UINT32 first_word, UINT32 words,
                           const char *s) {
  UINT32 i, p = 0;
  UINT32 len = (UINT32)strlen(s);

  for (i = 0; i < words; i++) {
    UINT8 hi = (p < len) ? (UINT8)s[p++] : (UINT8)' ';
    UINT8 lo = (p < len) ? (UINT8)s[p++] : (UINT8)' ';
    id[first_word + i] = (UINT16)(((UINT16)hi << 8) | lo);
  }
}

static void put_le16(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
}

static void put_le32(UINT8 *p, UINT32 v) {
  p[0] = (UINT8)(v & 0xFFu);
  p[1] = (UINT8)((v >> 8) & 0xFFu);
  p[2] = (UINT8)((v >> 16) & 0xFFu);
  p[3] = (UINT8)((v >> 24) & 0xFFu);
}

static void put_le64(UINT8 *p, UINT64 v) {
  put_le32(p, (UINT32)v);
  put_le32(p + 4, (UINT32)(v >> 32));
}

static int dummy_smart_ok(void *ctx, blk_smart_t *out) {
  (void)ctx;
  smart_reset(out);
  out->kind = BLK_SMART_KIND_ATA;
  out->health = BLK_SMART_HEALTH_GOOD;
  return BLK_SMART_RC_OK;
}

static int dummy_smart_unsup(void *ctx, blk_smart_t *out) {
  (void)ctx;
  (void)out;
  return BLK_SMART_RC_UNSUPPORTED;
}

int main(void) {
  blk_smart_t out;
  blk_smart_t out2;
  UINT8 data[512];
  UINT8 thr[512];
  UINT8 by_id[256];

  /* --- initial state -------------------------------------------------- */
  smart_reset(&out);
  CHECK(out.kind == BLK_SMART_KIND_UNKNOWN);
  CHECK(out.health == BLK_SMART_HEALTH_UNKNOWN);
  CHECK(out.flags == 0u);
  CHECK(out.warning_flags == 0u);
  CHECK(out.temperature_c == 0);
  CHECK(out.reallocated_sectors == 0u);
  CHECK(out.model[0] == '\0' && out.serial[0] == '\0');

  /* --- ATA IDENTIFY strings (byte-swapped words, space padded) -------- */
  {
    UINT16 id[256];
    char model[24];
    char serial[16];

    memset(id, 0, sizeof(id));
    put_ata_string(id, 10u, 10u, "SN12345678");
    put_ata_string(id, 27u, 20u, "TEST DISK SMART 1234");
    smart_parse_ata_identify(id, model, sizeof(model), serial, sizeof(serial));
    CHECK(strcmp(model, "TEST DISK SMART 1234") == 0);
    CHECK(strcmp(serial, "SN12345678") == 0);

    /* Longer than destination: truncated and still NUL terminated. */
    put_ata_string(id, 27u, 20u, "VERY LONG DISK MODEL NAME 0123456789");
    put_ata_string(id, 10u, 10u, "SERIAL-LONGER-THAN-16");
    smart_parse_ata_identify(id, model, 8u, serial, 6u);
    CHECK(strcmp(model, "VERY LO") == 0);
    CHECK(strcmp(serial, "SERIA") == 0); /* 6-byte buffer holds 5 chars + NUL */
    /* NULL identify clears outputs instead of leaving garbage. */
    model[0] = 'x';
    serial[0] = 'y';
    smart_parse_ata_identify(NULL, model, sizeof(model), serial, sizeof(serial));
    CHECK(model[0] == '\0' && serial[0] == '\0');
  }

  /* --- ATA thresholds table ------------------------------------------ */
  memset(thr, 0, sizeof(thr));
  thr[2u] = 5u;    thr[3u] = 10u;
  thr[14u] = 197u; thr[15u] = 5u;
  thr[26u] = 194u; thr[27u] = 0u;
  memset(by_id, 0xAA, sizeof(by_id));
  smart_parse_ata_thresholds(thr, by_id);
  CHECK(by_id[5] == 10u);
  CHECK(by_id[197] == 5u);
  CHECK(by_id[194] == 0u);
  CHECK(by_id[0] == 0u);
  CHECK(by_id[255] == 0u);
  smart_parse_ata_thresholds(thr, by_id);
  CHECK(by_id[5] == 10u); /* repeat call yields same table */

  /* --- ATA healthy disk ---------------------------------------------- */
  memset(data, 0, sizeof(data));
  data[0] = 0x10u;
  data[1] = 0x00u;
  put_attr(data, 0u, 5u,   0x0003u, 100u, 100u, 0u);
  put_attr(data, 1u, 9u,   0x0032u, 99u,  99u,  12345u);
  put_attr(data, 2u, 12u,  0x0032u, 98u,  98u,  42u);
  put_attr(data, 3u, 190u, 0x0022u, 60u,  55u,  40u);
  put_attr(data, 4u, 194u, 0x0022u, 66u,  60u,  35u);
  put_attr(data, 5u, 197u, 0x0032u, 100u, 100u, 0u);
  put_attr(data, 6u, 198u, 0x0030u, 100u, 100u, 0u);
  put_attr(data, 7u, 199u, 0x003Eu, 200u, 200u, 0u);
  put_attr(data, 8u, 230u, 0x0032u, 95u,  90u,  0u);
  put_attr(data, 9u, 241u, 0x0032u, 100u, 100u, 0u);
  memset(thr, 0, sizeof(thr));
  thr[2u] = 5u; thr[3u] = 10u;
  smart_parse_ata_thresholds(thr, by_id);
  smart_reset(&out);
  strcpy(out.model, "TEST DISK");
  strcpy(out.serial, "SN1");
  smart_parse_ata_data(data, by_id, &out);
  CHECK(out.kind == BLK_SMART_KIND_ATA);
  CHECK(out.health == BLK_SMART_HEALTH_GOOD);
  CHECK(out.warning_flags == 0u);
  CHECK((out.flags & BLK_SMART_INFO_TEMP_VALID) != 0u);
  CHECK(out.temperature_c == 35); /* attribute 194 preferred over 190 */
  CHECK(out.power_on_hours == 12345u);
  CHECK(out.power_cycles == 42u);
  CHECK(out.reallocated_sectors == 0u);
  CHECK(out.pending_sectors == 0u);
  CHECK(out.uncorrectable_sectors == 0u);
  CHECK(out.crc_errors == 0u);
  CHECK(out.wear_percent == 5u);
  CHECK((out.flags & BLK_SMART_INFO_WEAR_VALID) != 0u);
  CHECK((out.flags & BLK_SMART_INFO_ATTRS_VALID) != 0u);
  CHECK(strcmp(out.model, "TEST DISK") == 0);
  CHECK(strcmp(out.serial, "SN1") == 0);

  /* No thresholds: attributes still parse and stay GOOD. */
  smart_reset(&out2);
  smart_parse_ata_data(data, NULL, &out2);
  CHECK(out2.health == BLK_SMART_HEALTH_GOOD);
  CHECK(out2.temperature_c == 35);

  /* --- ATA bad-sector / temperature warnings ------------------------- */
  memset(data, 0, sizeof(data));
  put_attr(data, 0u, 5u,   0x0003u, 90u, 80u, 8u);
  put_attr(data, 1u, 187u, 0x0032u, 80u, 70u, 3u);
  put_attr(data, 2u, 194u, 0x0022u, 30u, 20u, 61u);
  put_attr(data, 3u, 197u, 0x0032u, 80u, 70u, 2u);
  put_attr(data, 4u, 198u, 0x0030u, 80u, 70u, 1u);
  put_attr(data, 5u, 199u, 0x003Eu, 190u, 190u, 4u);
  smart_reset(&out);
  smart_parse_ata_data(data, NULL, &out);
  CHECK(out.health == BLK_SMART_HEALTH_WARNING);
  CHECK(out.temperature_c == 61);
  CHECK((out.warning_flags & BLK_SMART_WARN_REALLOCATED) != 0u);
  CHECK((out.warning_flags & BLK_SMART_WARN_PENDING) != 0u);
  CHECK((out.warning_flags & BLK_SMART_WARN_UNCORRECTABLE) != 0u);
  CHECK((out.warning_flags & BLK_SMART_WARN_CRC) != 0u);
  CHECK((out.warning_flags & BLK_SMART_WARN_TEMPERATURE) != 0u);
  CHECK((out.warning_flags & BLK_SMART_WARN_THRESHOLD) == 0u);
  CHECK(out.uncorrectable_sectors == 3u); /* max(187, 198) */
  CHECK(out.reallocated_sectors == 8u);
  CHECK(out.pending_sectors == 2u);
  CHECK(out.crc_errors == 4u);

  /* --- ATA prefailure threshold exceeded -> FAILING ------------------ */
  memset(data, 0, sizeof(data));
  put_attr(data, 0u, 5u, 0x0003u, 10u, 20u, 100u);
  put_attr(data, 1u, 9u, 0x0022u, 10u, 20u, 100u);
  memset(thr, 0, sizeof(thr));
  thr[2u] = 5u; thr[3u] = 10u;
  thr[14u] = 9u; thr[15u] = 9u;
  smart_parse_ata_thresholds(thr, by_id);
  smart_reset(&out);
  smart_parse_ata_data(data, by_id, &out);
  CHECK(out.health == BLK_SMART_HEALTH_FAILING);
  CHECK((out.warning_flags & BLK_SMART_WARN_THRESHOLD) != 0u);

  /* Advisory (non-prefailure) attribute at its threshold is not failing. */
  memset(data, 0, sizeof(data));
  put_attr(data, 0u, 5u, 0x0002u, 10u, 20u, 0u);
  smart_reset(&out);
  smart_parse_ata_data(data, by_id, &out);
  CHECK((out.warning_flags & BLK_SMART_WARN_THRESHOLD) == 0u);
  CHECK(out.health == BLK_SMART_HEALTH_GOOD);

  /* Temperature >= 70 C escalates to FAILING. */
  memset(data, 0, sizeof(data));
  put_attr(data, 0u, 5u,   0x0003u, 100u, 100u, 0u);
  put_attr(data, 1u, 194u, 0x0022u, 20u,  20u,  72u);
  smart_reset(&out);
  smart_parse_ata_data(data, NULL, &out);
  CHECK(out.temperature_c == 72);
  CHECK((out.warning_flags & BLK_SMART_WARN_TEMPERATURE) != 0u);
  CHECK(out.health == BLK_SMART_HEALTH_FAILING);

  /* Wear attribute 177/233 and empty data handling. */
  memset(data, 0, sizeof(data));
  put_attr(data, 0u, 233u, 0x0032u, 88u, 80u, 0u);
  smart_reset(&out);
  smart_parse_ata_data(data, NULL, &out);
  CHECK(out.wear_percent == 12u);
  CHECK((out.warning_flags & BLK_SMART_WARN_WEAR) == 0u);
  memset(data, 0, sizeof(data));
  smart_reset(&out);
  smart_parse_ata_data(data, NULL, &out);
  CHECK(out.health == BLK_SMART_HEALTH_UNKNOWN);
  CHECK((out.flags & BLK_SMART_INFO_ATTRS_VALID) == 0u);

  /* --- ATA RETURN STATUS folding ------------------------------------- */
  smart_reset(&out);
  smart_apply_ata_return_status(0, &out);
  CHECK(out.health == BLK_SMART_HEALTH_GOOD);
  smart_apply_ata_return_status(1, &out);
  CHECK(out.health == BLK_SMART_HEALTH_FAILING);
  CHECK((out.warning_flags & BLK_SMART_WARN_THRESHOLD) != 0u);
  smart_apply_ata_return_status(0, &out);
  CHECK(out.health == BLK_SMART_HEALTH_FAILING); /* healthy answer cannot clear fail */

  /* --- NVMe IDENTIFY -------------------------------------------------- */
  {
    UINT8 id[64];
    char model[24];
    char serial[16];

    memset(id, 0, sizeof(id));
    memset(id + 4u, ' ', 20u);
    memset(id + 24u, ' ', 40u);
    memcpy(id + 4u, "NVME-SN-1234", 12u);
    memcpy(id + 24u, "Novus NVMe 9000", 15u);
    smart_parse_nvme_identify(id, model, sizeof(model), serial, sizeof(serial));
    CHECK(strcmp(model, "Novus NVMe 9000") == 0);
    CHECK(strcmp(serial, "NVME-SN-1234") == 0);
  }

  /* --- NVMe SMART/Health log healthy ---------------------------------- */
  {
    UINT8 log[512];

    memset(log, 0, sizeof(log));
    log[0] = 0u;
    put_le16(log + 1u, 314u); /* 41 C */
    log[11] = 100u;
    log[12] = 10u;
    log[13] = 7u;
    put_le64(log + 96u, 55u);
    put_le64(log + 112u, 1234u);
    put_le64(log + 144u, 0u);
    smart_reset(&out);
    strcpy(out.model, "NVMe");
    strcpy(out.serial, "SN");
    smart_parse_nvme_log(log, &out);
    CHECK(out.kind == BLK_SMART_KIND_NVME);
    CHECK(out.health == BLK_SMART_HEALTH_GOOD);
    CHECK(out.warning_flags == 0u);
    CHECK((out.flags & BLK_SMART_INFO_TEMP_VALID) != 0u);
    CHECK(out.temperature_c == 41);
    CHECK(out.power_cycles == 55u);
    CHECK(out.power_on_hours == 1234u);
    CHECK(out.wear_percent == 7u);
    CHECK(out.media_errors == 0u);
    CHECK(out.uncorrectable_sectors == 0u);
    CHECK(out.critical_warning == 0u);
    CHECK(strcmp(out.model, "NVMe") == 0 && strcmp(out.serial, "SN") == 0);

    /* Degraded reliability + media errors + high temp -> FAILING. */
    log[0] = 0x04u;
    put_le16(log + 1u, 273u + 70u);
    put_le64(log + 144u, 3u);
    smart_reset(&out);
    smart_parse_nvme_log(log, &out);
    CHECK(out.health == BLK_SMART_HEALTH_FAILING);
    CHECK(out.temperature_c == 70);
    CHECK(out.media_errors == 3u);
    CHECK(out.uncorrectable_sectors == 3u);
    CHECK((out.warning_flags & BLK_SMART_WARN_MEDIA) != 0u);
    CHECK((out.warning_flags & BLK_SMART_WARN_UNCORRECTABLE) != 0u);
    CHECK((out.warning_flags & BLK_SMART_WARN_TEMPERATURE) != 0u);
    CHECK((out.warning_flags & BLK_SMART_WARN_CRITICAL) != 0u);
    CHECK(out.critical_warning == 0x04u);

    /* Spare below threshold and wear >= 90 -> WARNING. */
    memset(log, 0, sizeof(log));
    put_le16(log + 1u, 273u + 55u);
    log[11] = 3u;
    log[12] = 10u;
    log[13] = 91u;
    smart_reset(&out);
    smart_parse_nvme_log(log, &out);
    CHECK(out.health == BLK_SMART_HEALTH_WARNING);
    CHECK(out.temperature_c == 55);
    CHECK((out.warning_flags & BLK_SMART_WARN_CRITICAL) != 0u);
    CHECK((out.warning_flags & BLK_SMART_WARN_WEAR) != 0u);
    CHECK((out.warning_flags & BLK_SMART_WARN_TEMPERATURE) == 0u);

    /* Invalid Kelvin (0) leaves temperature not valid. */
    memset(log, 0, sizeof(log));
    put_le16(log + 1u, 0u);
    smart_reset(&out);
    smart_parse_nvme_log(log, &out);
    CHECK((out.flags & BLK_SMART_INFO_TEMP_VALID) == 0u);
    CHECK(out.health == BLK_SMART_HEALTH_GOOD);
    CHECK(out.warning_flags == 0u); /* 0/0 spare must not alert */

    /* Large counters clamp instead of wrapping. */
    memset(log, 0, sizeof(log));
    put_le16(log + 1u, 300u);
    put_le64(log + 96u, 0x12345678ULL);
    put_le64(log + 112u, 0x100000000ULL);
    put_le64(log + 144u, 0xFFFFFFFFFULL);
    smart_reset(&out);
    smart_parse_nvme_log(log, &out);
    CHECK(out.media_errors == 0xFFFFFFFFu);
    CHECK(out.uncorrectable_sectors == 0xFFFFFFFFu);
    CHECK(out.power_cycles == 0x12345678u);
    CHECK(out.power_on_hours == 0xFFFFFFFFu);
  }

  /* --- block layer smart hook dispatch ------------------------------- */
  {
    blkdev_t dev;
    UINT8 dummy_ctx;

    memset(&dev, 0, sizeof(dev));
    smart_reset(&out);
    CHECK(blkdev_smart(NULL, &out) == BLK_SMART_RC_UNSUPPORTED);
    CHECK(blkdev_smart(&dev, &out) == BLK_SMART_RC_UNSUPPORTED);
    CHECK(blkdev_smart(&dev, NULL) == BLK_SMART_RC_ERROR);
    dev.smart = dummy_smart_ok;
    dev.ctx = &dummy_ctx;
    CHECK(blkdev_smart(&dev, &out) == BLK_SMART_RC_OK);
    CHECK(out.health == BLK_SMART_HEALTH_GOOD);
    dev.smart = dummy_smart_unsup;
    CHECK(blkdev_smart(&dev, &out) == BLK_SMART_RC_UNSUPPORTED);
    dev.smart = dummy_smart_ok;
    dev.flags = BLKDEV_FLAG_MEDIA_GONE;
    CHECK(blkdev_smart(&dev, &out) == BLK_SMART_RC_ERROR);
  }

  printf("[SMART-TEST] %u checks passed\n", (unsigned)checks);
  return 0;
}
