/**
 * Novus OS - system information detail collector (sysinfo 0x0337/0x0338).
 *
 * Gathers CPU identity (CPUID + boot-stage shared memory), motherboard and
 * firmware identity (SMBIOS tables), GPU/display summary, live memory
 * counters and the OS version into six fixed 112-byte pages. Each page is
 * returned inside one 128-byte sysinfo reply, so the client fetches the six
 * categories with six small requests.
 */

#ifndef NOVUS_SYSDETAIL_H
#define NOVUS_SYSDETAIL_H

#include "sysinfo.h"

/* Fill `rsp` for page 0..SYSINFO_SYSDETAIL_PAGES-1. Unknown pages produce
 * status = SYSINFO_SYSDETAIL_STATUS_BAD_PAGE with zeroed data. */
void sysdetail_fill_page(UINT32 page, sysinfo_sysdetail_rsp_t *rsp);

#endif /* NOVUS_SYSDETAIL_H */
