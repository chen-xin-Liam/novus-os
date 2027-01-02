/**
 * Novus OS - SMART / disk health parsers.
 *
 * No kernel calls here: the same code runs in ring 0 and in the host
 * regression binaries. All multi-byte fields on disk are little-endian.
 */
#include "smart.h"

static void sm_zero(void *ptr, UINT32 len) {
  UINT8 *p = (UINT8 *)ptr;
  UINT32 i;

  for (i = 0; i < len; i++) {
    p[i] = 0;
  }
}

static UINT16 sm_le16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 sm_le32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) |
         ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT64 sm_le64(const UINT8 *p) {
  return (UINT64)sm_le32(p) | ((UINT64)sm_le32(p + 4) << 32);
}

static UINT32 sm_clamp32(UINT64 v) {
  return (v > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (UINT32)v;
}

/* Copy a fixed-width ASCII field, dropping leading/trailing spaces and NULs.
 * The destination is NUL-terminated even when the source fills it. */
static void sm_copy_trim(char *dst, UINT32 cap, const char *src, UINT32 len) {
  UINT32 start = 0;
  UINT32 end = len;
  UINT32 out = 0;

  if (dst == NULL || cap == 0u) {
    return;
  }
  if (src != NULL) {
    while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\0')) {
      end--;
    }
    while (start < end && (src[start] == ' ' || src[start] == '\0')) {
      start++;
    }
    while (start < end && out + 1u < cap) {
      char c = src[start++];
      dst[out++] = (c >= 0x20 && c < 0x7F) ? c : ' ';
    }
  }
  dst[out] = '\0';
}

void smart_reset(blk_smart_t *out) {
  if (out == NULL) {
    return;
  }
  sm_zero(out, (UINT32)sizeof(*out));
  out->temperature_c = 0;
  out->health = BLK_SMART_HEALTH_UNKNOWN;
}

void smart_parse_ata_identify(const UINT16 *id, char *model, UINT32 model_cap,
                              char *serial, UINT32 serial_cap) {
  char serial_raw[20];
  char model_raw[40];
  UINT32 i;

  if (id == NULL) {
    if (model != NULL && model_cap != 0u) {
      model[0] = '\0';
    }
    if (serial != NULL && serial_cap != 0u) {
      serial[0] = '\0';
    }
    return;
  }
  for (i = 0; i < 10u; i++) {
    UINT16 w = id[10u + i];
    serial_raw[i * 2u] = (char)(w >> 8);
    serial_raw[i * 2u + 1u] = (char)(w & 0xFFu);
  }
  for (i = 0; i < 20u; i++) {
    UINT16 w = id[27u + i];
    model_raw[i * 2u] = (char)(w >> 8);
    model_raw[i * 2u + 1u] = (char)(w & 0xFFu);
  }
  sm_copy_trim(serial, serial_cap, serial_raw, 20u);
  sm_copy_trim(model, model_cap, model_raw, 40u);
}

void smart_parse_nvme_identify(const UINT8 *id, char *model, UINT32 model_cap,
                               char *serial, UINT32 serial_cap) {
  if (id == NULL) {
    if (model != NULL && model_cap != 0u) {
      model[0] = '\0';
    }
    if (serial != NULL && serial_cap != 0u) {
      serial[0] = '\0';
    }
    return;
  }
  sm_copy_trim(serial, serial_cap, (const char *)(id + 4u), 20u);
  sm_copy_trim(model, model_cap, (const char *)(id + 24u), 40u);
}

void smart_parse_ata_thresholds(const UINT8 *thresholds, UINT8 *by_id) {
  UINT32 i;

  if (by_id == NULL) {
    return;
  }
  sm_zero(by_id, 256u);
  if (thresholds == NULL) {
    return;
  }
  for (i = 0; i < SMART_ATA_ATTR_COUNT; i++) {
    UINT32 off = 2u + i * 12u;
    UINT8 id = thresholds[off];

    if (id != 0u) {
      by_id[id] = thresholds[off + 1u];
    }
  }
}

void smart_parse_ata_data(const UINT8 *data, const UINT8 *threshold_by_id,
                          blk_smart_t *out) {
  UINT32 i;
  UINT32 attrs = 0;
  UINT32 reported_uncorr = 0;
  UINT32 offline_uncorr = 0;
  UINT32 seen_temp = 0;
  int    threshold_fail = 0;

  if (data == NULL || out == NULL) {
    return;
  }
  out->kind = BLK_SMART_KIND_ATA;
  out->warning_flags = 0;
  out->reallocated_sectors = 0;
  out->pending_sectors = 0;
  out->uncorrectable_sectors = 0;
  out->crc_errors = 0;
  out->wear_percent = 0;
  out->media_errors = 0;
  out->critical_warning = 0;
  out->flags &= ~(BLK_SMART_INFO_TEMP_VALID |
                  BLK_SMART_INFO_POWER_ON_VALID |
                  BLK_SMART_INFO_POWER_CYCLES_VALID |
                  BLK_SMART_INFO_WEAR_VALID |
                  BLK_SMART_INFO_ATTRS_VALID);
  out->health = BLK_SMART_HEALTH_UNKNOWN;

  for (i = 0; i < SMART_ATA_ATTR_COUNT; i++) {
    UINT32 off = 2u + i * 12u;
    UINT8  id = data[off];
    UINT16 flags;
    UINT8  value;
    UINT64 raw;

    if (id == 0u) {
      continue;
    }
    attrs++;
    flags = (UINT16)((UINT16)data[off + 1u] |
                     ((UINT16)data[off + 2u] << 8));
    value = data[off + 3u];
    raw = 0;
    {
      UINT32 b;
      for (b = 0; b < 6u; b++) {
        raw |= (UINT64)data[off + 5u + b] << (b * 8u);
      }
    }
    switch (id) {
    case 5u:
      out->reallocated_sectors = sm_clamp32(raw);
      break;
    case 9u:
      out->power_on_hours = sm_clamp32(raw);
      out->flags |= BLK_SMART_INFO_POWER_ON_VALID;
      break;
    case 12u:
      out->power_cycles = sm_clamp32(raw);
      out->flags |= BLK_SMART_INFO_POWER_CYCLES_VALID;
      break;
    case 187u:
      reported_uncorr = sm_clamp32(raw);
      break;
    case 190u:
    case 194u:
    case 231u: {
      UINT32 t = (UINT32)(raw & 0xFFFFu);
      if (t > 200u) {
        t = (UINT32)(raw & 0xFFu);
      }
      if (t > 0u && t < 200u) {
        /* Prefer 194 (Temperature_Celsius), then 190, then 231. */
        if (seen_temp == 0u || id == 194u) {
          out->temperature_c = (INT32)t;
          out->flags |= BLK_SMART_INFO_TEMP_VALID;
          seen_temp = 1u;
        }
      }
      break;
    }
    case 197u:
      out->pending_sectors = sm_clamp32(raw);
      break;
    case 198u:
      offline_uncorr = sm_clamp32(raw);
      break;
    case 199u:
      out->crc_errors = sm_clamp32(raw);
      break;
    case 177u:
    case 230u:
    case 233u:
      if (value <= 100u) {
        out->wear_percent = 100u - (UINT32)value;
        out->flags |= BLK_SMART_INFO_WEAR_VALID;
      }
      break;
    default:
      break;
    }
    if (threshold_by_id != NULL &&
        (flags & 0x0001u) != 0u) { /* prefailure attribute */
      UINT8 threshold = threshold_by_id[id];
      if (threshold != 0u && value <= threshold) {
        threshold_fail = 1;
      }
    }
  }

  if (attrs == 0u) {
    return;
  }
  out->flags |= BLK_SMART_INFO_ATTRS_VALID;
  out->uncorrectable_sectors = (offline_uncorr > reported_uncorr)
                                   ? offline_uncorr
                                   : reported_uncorr;

  if (out->reallocated_sectors != 0u) {
    out->warning_flags |= BLK_SMART_WARN_REALLOCATED;
  }
  if (out->pending_sectors != 0u) {
    out->warning_flags |= BLK_SMART_WARN_PENDING;
  }
  if (out->uncorrectable_sectors != 0u) {
    out->warning_flags |= BLK_SMART_WARN_UNCORRECTABLE;
  }
  if (out->crc_errors != 0u) {
    out->warning_flags |= BLK_SMART_WARN_CRC;
  }
  if ((out->flags & BLK_SMART_INFO_TEMP_VALID) != 0u) {
    if (out->temperature_c >= SMART_TEMP_WARN_C) {
      out->warning_flags |= BLK_SMART_WARN_TEMPERATURE;
    }
  }
  if ((out->flags & BLK_SMART_INFO_WEAR_VALID) != 0u &&
      out->wear_percent >= 90u) {
    out->warning_flags |= BLK_SMART_WARN_WEAR;
  }
  if (threshold_fail) {
    out->warning_flags |= BLK_SMART_WARN_THRESHOLD;
    out->health = BLK_SMART_HEALTH_FAILING;
  } else if (out->warning_flags != 0u ||
             ((out->flags & BLK_SMART_INFO_TEMP_VALID) != 0u &&
              out->temperature_c >= SMART_TEMP_FAIL_C)) {
    out->health = BLK_SMART_HEALTH_WARNING;
  } else {
    out->health = BLK_SMART_HEALTH_GOOD;
  }
  if ((out->flags & BLK_SMART_INFO_TEMP_VALID) != 0u &&
      out->temperature_c >= SMART_TEMP_FAIL_C) {
    out->health = BLK_SMART_HEALTH_FAILING;
  }
}

void smart_parse_nvme_log(const UINT8 *log, blk_smart_t *out) {
  UINT32 kelvin;
  UINT32 wear;
  UINT32 spare;
  UINT32 spare_thr;
  UINT32 cw;
  UINT64 media;

  if (log == NULL || out == NULL) {
    return;
  }
  out->kind = BLK_SMART_KIND_NVME;
  out->warning_flags = 0;
  out->reallocated_sectors = 0;
  out->pending_sectors = 0;
  out->uncorrectable_sectors = 0;
  out->crc_errors = 0;
  out->wear_percent = 0;
  out->media_errors = 0;
  out->critical_warning = 0;
  out->power_on_hours = 0;
  out->power_cycles = 0;
  out->temperature_c = 0;
  out->flags &= ~(BLK_SMART_INFO_TEMP_VALID |
                  BLK_SMART_INFO_POWER_ON_VALID |
                  BLK_SMART_INFO_POWER_CYCLES_VALID |
                  BLK_SMART_INFO_WEAR_VALID |
                  BLK_SMART_INFO_ATTRS_VALID);

  cw = log[0];
  out->critical_warning = cw;
  kelvin = sm_le16(log + 1u);
  if (kelvin >= 200u && kelvin <= 500u) {
    out->temperature_c = (INT32)(kelvin - 273u);
    out->flags |= BLK_SMART_INFO_TEMP_VALID;
  }
  spare = log[11];
  spare_thr = log[12];
  wear = log[13];
  if (wear <= 100u) {
    out->wear_percent = wear;
    out->flags |= BLK_SMART_INFO_WEAR_VALID;
  }
  /* 128-bit counters: keep the low 64 bits and clamp to 32. */
  out->power_cycles = sm_clamp32(sm_le64(log + 96u));
  out->flags |= BLK_SMART_INFO_POWER_CYCLES_VALID;
  out->power_on_hours = sm_clamp32(sm_le64(log + 112u));
  out->flags |= BLK_SMART_INFO_POWER_ON_VALID;
  media = sm_le64(log + 144u);
  out->media_errors = sm_clamp32(media);
  out->uncorrectable_sectors = out->media_errors;
  out->flags |= BLK_SMART_INFO_ATTRS_VALID;
  out->health = BLK_SMART_HEALTH_GOOD;

  if (out->media_errors != 0u) {
    out->warning_flags |= BLK_SMART_WARN_MEDIA |
                          BLK_SMART_WARN_UNCORRECTABLE;
  }
  if (spare_thr != 0u && spare <= spare_thr) {
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if ((cw & 0x01u) != 0u) { /* available spare below threshold */
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if ((cw & 0x02u) != 0u) { /* temperature threshold exceeded */
    out->warning_flags |= BLK_SMART_WARN_TEMPERATURE;
  }
  if ((cw & 0x04u) != 0u) { /* degraded reliability */
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if ((cw & 0x08u) != 0u) { /* read-only mode */
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if ((cw & 0x20u) != 0u) { /* persistent memory region read-only */
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if (cw != 0u) {
    out->warning_flags |= BLK_SMART_WARN_CRITICAL;
  }
  if ((out->flags & BLK_SMART_INFO_TEMP_VALID) != 0u &&
      out->temperature_c >= SMART_TEMP_WARN_C) {
    out->warning_flags |= BLK_SMART_WARN_TEMPERATURE;
  }
  if ((out->flags & BLK_SMART_INFO_WEAR_VALID) != 0u &&
      out->wear_percent >= 90u) {
    out->warning_flags |= BLK_SMART_WARN_WEAR;
  }

  if ((cw & 0x04u) != 0u || (cw & 0x08u) != 0u ||
      (cw & 0x20u) != 0u ||
      ((out->flags & BLK_SMART_INFO_TEMP_VALID) != 0u &&
       out->temperature_c >= SMART_TEMP_FAIL_C)) {
    out->health = BLK_SMART_HEALTH_FAILING;
  } else if (out->warning_flags != 0u) {
    out->health = BLK_SMART_HEALTH_WARNING;
  }
}

void smart_apply_ata_return_status(int failing, blk_smart_t *out) {
  if (out == NULL) {
    return;
  }
  if (failing) {
    out->health = BLK_SMART_HEALTH_FAILING;
    out->warning_flags |= BLK_SMART_WARN_THRESHOLD;
  } else if (out->health == BLK_SMART_HEALTH_UNKNOWN) {
    out->health = BLK_SMART_HEALTH_GOOD;
  }
}
