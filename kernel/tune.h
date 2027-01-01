/**
 * Novus OS - low-level tuning interface (TUNE).
 *
 * Shared numeric constants for the scheduler tuning path. Applications use
 * SYS_TUNE (84) or the sysinfo SYSINFO_REQ_TUNE protocol to adjust their own
 * scheduling class / slice, and a privileged settings client can adjust the
 * global scheduler mode. Everything is fixed-width and allocation-free.
 */

#ifndef NOVUS_TUNE_H
#define NOVUS_TUNE_H

/* Tuning item ids (sysinfo tune id / SYS_TUNE first argument). */
#define TUNE_ID_PRIO   1u /* per-task scheduling class (TUNE_PRIO_*) */
#define TUNE_ID_SLICE  2u /* per-task explicit slice in ticks, 0 = auto */
#define TUNE_ID_MODE   3u /* global scheduler mode (TUNE_MODE_*), sysinfo only */
#define TUNE_ID_RESET  4u /* reset task tuning to defaults (value = bit mask) */

/* Per-task scheduling classes. NORMAL is the default and preserves the
 * existing 4-tick slice. The others scale the slice and the selection
 * preference; the starvation guard still bounds waiting to 32 ticks. */
#define TUNE_PRIO_IDLE   0u
#define TUNE_PRIO_LOW    1u
#define TUNE_PRIO_NORMAL 2u
#define TUNE_PRIO_HIGH   3u

/* Explicit per-task slice override: 0 restores automatic sizing. */
#define TUNE_SLICE_AUTO 0u
#define TUNE_SLICE_MAX  32u

/* Global scheduler modes. */
#define TUNE_MODE_BALANCED   0u /* default 4-tick base slice */
#define TUNE_MODE_LATENCY    1u /* 2-tick base slice: lower wake latency */
#define TUNE_MODE_THROUGHPUT 2u /* 8-tick base slice: fewer switches */

#define TUNE_SUPPORTED_MASK 0x1Eu /* bits for ids 1..4 */

#endif /* NOVUS_TUNE_H */
