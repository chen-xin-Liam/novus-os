/**
 * Novus OS - Intel PCH/CPU panel backlight control (Sandy/Ivy Bridge).
 *
 * The ThinkPad L430 uses an Intel HD 3000/4000 with the PCH PWM backlight
 * (BLC_PWM_PCH_CTL1/2 at 0xC8250/0xC8254 in the graphics MMIO window).
 * UEFI leaves the panel lit through its own GOP setup, so this driver keeps
 * the existing duty cycle when enabling the hardware PWM instead of forcing
 * a specific brightness. Ivy Bridge (LPT PCH) selects the PCH duty register
 * with override; Sandy Bridge (CPT PCH) drives CPU_CTL and gates through the
 * PCH. Fn brightness hotkeys themselves arrive through the EC/ACPI HKEY
 * method, which this ACPI-table-only kernel does not interpret yet.
 */

#include "novus/driver.h"
#include "kernel.h"
#include "cpu.h"
#include "gpu_intel.h"

#define INTEL_BLC_PWM_CPU_CTL2  0x48250u
#define INTEL_BLC_PWM_CPU_CTL   0x48254u
#define INTEL_BLC_PWM_PCH_CTL1  0xC8250u
#define INTEL_BLC_PWM_PCH_CTL2  0xC8254u
#define INTEL_BLM_PWM_ENABLE    (1u << 31)
#define INTEL_BLM_PCH_ENABLE    (1u << 31)
#define INTEL_BLM_PCH_OVERRIDE  (1u << 30)
#define INTEL_BLM_PCH_POLARITY  (1u << 29)
#define INTEL_BLM_DUTY_MASK     0xFFFFu

static UINT32 g_bl_ready;
static UINT32 g_bl_percent;
static UINT32 g_bl_max;
static UINT32 g_bl_lpt;

static volatile UINT32 *bl_reg(UINT32 off) {
  UINT64 base = intel_gpu_mmio();

  if (base == 0u) return (volatile UINT32 *)0;
  return (volatile UINT32 *)(UINTN)(base + off);
}

static void bl_posting_read(volatile UINT32 *r) {
  if (r != 0) (void)*r;
}

static void bl_delay(UINT32 us) { cpu_delay_us(us); }

void intel_backlight_init(void) {
  volatile UINT32 *ctl1_r;
  volatile UINT32 *ctl2_r;
  volatile UINT32 *cpu1_r;
  volatile UINT32 *cpu2_r;
  UINT32 gen;
  UINT32 ctl1;
  UINT32 ctl2;
  UINT32 max;
  UINT32 duty;

  if (g_bl_ready || !intel_gpu_ready()) return;
  gen = intel_gpu_generation();
  if (gen != INTEL_GEN6 && gen != INTEL_GEN7) return;
  ctl1_r = bl_reg(INTEL_BLC_PWM_PCH_CTL1);
  ctl2_r = bl_reg(INTEL_BLC_PWM_PCH_CTL2);
  cpu1_r = bl_reg(INTEL_BLC_PWM_CPU_CTL);
  cpu2_r = bl_reg(INTEL_BLC_PWM_CPU_CTL2);
  if (ctl1_r == 0 || ctl2_r == 0 || cpu1_r == 0 || cpu2_r == 0) return;
  ctl2 = *ctl2_r;
  if (ctl2 == 0xFFFFFFFFu) return;
  max = (ctl2 >> 16) & 0xFFFFu;
  if (max == 0u) max = 0xFFFFu;

  /* Disable both PWM paths before re-programming them. */
  ctl1 = *ctl1_r;
  if ((ctl1 & INTEL_BLM_PCH_ENABLE) != 0u) {
    *ctl1_r = ctl1 & ~INTEL_BLM_PCH_ENABLE;
  }
  {
    UINT32 cpu2 = *cpu2_r;
    if ((cpu2 & INTEL_BLM_PWM_ENABLE) != 0u) {
      *cpu2_r = cpu2 & ~INTEL_BLM_PWM_ENABLE;
    }
  }

  if (gen == INTEL_GEN7) {
    /* LPT PCH (Ivy Bridge): max period in the upper half, duty in the low
     * half, override bit selects the PCH duty generator. Preserve polarity. */
    duty = ctl2 & INTEL_BLM_DUTY_MASK;
    if (duty == 0u || duty > max) duty = max;
    *ctl2_r = (max << 16) | duty;
    bl_posting_read(ctl2_r);
    ctl1 = *ctl1_r;
    ctl1 &= ~INTEL_BLM_PCH_ENABLE;
    ctl1 |= INTEL_BLM_PCH_OVERRIDE;
    *ctl1_r = ctl1;
    bl_posting_read(ctl1_r);
    *ctl1_r = ctl1 | INTEL_BLM_PCH_ENABLE;
    bl_posting_read(ctl1_r);
    bl_delay(1000u);
    *ctl2_r = (max << 16) | duty;
    g_bl_max = max;
    g_bl_percent = (duty * 100u) / max;
    g_bl_lpt = 1u;
  } else {
    /* CPT PCH (Sandy Bridge): CPU PWM supplies the duty cycle, the PCH
     * block gates it. Pipe A selection is 0 in BLM_PIPE(TRANSCODER_A). */
    UINT32 cpu1 = *cpu1_r;
    duty = cpu1 & INTEL_BLM_DUTY_MASK;
    if (duty == 0u || duty > max) duty = max;
    *cpu2_r = 0u;
    bl_posting_read(cpu2_r);
    *cpu2_r = INTEL_BLM_PWM_ENABLE;
    bl_posting_read(cpu2_r);
    bl_delay(1000u);
    *cpu1_r = (cpu1 & ~INTEL_BLM_DUTY_MASK) | duty;
    bl_posting_read(cpu1_r);
    *ctl2_r = max << 16;
    bl_posting_read(ctl2_r);
    ctl1 = *ctl1_r;
    ctl1 &= ~INTEL_BLM_PCH_ENABLE;
    ctl1 &= ~INTEL_BLM_PCH_OVERRIDE;
    *ctl1_r = ctl1;
    bl_posting_read(ctl1_r);
    *ctl1_r = ctl1 | INTEL_BLM_PCH_ENABLE;
    bl_posting_read(ctl1_r);
    bl_delay(1000u);
    g_bl_max = max;
    g_bl_percent = (duty * 100u) / max;
    g_bl_lpt = 0u;
  }
  g_bl_ready = 1u;
}

int intel_backlight_ready(void) { return (int)g_bl_ready; }
UINT32 intel_backlight_percent(void) { return g_bl_percent; }
UINT32 intel_backlight_max(void) { return g_bl_max; }

int intel_backlight_set(UINT32 percent) {
  volatile UINT32 *ctl1_r;
  volatile UINT32 *ctl2_r;
  volatile UINT32 *cpu1_r;
  UINT32 level;

  if (!g_bl_ready || g_bl_max == 0u) return -1;
  if (percent > 100u) percent = 100u;
  level = (g_bl_max * percent) / 100u;
  if (percent != 0u && level == 0u) level = 1u;
  if (g_bl_lpt) {
    ctl2_r = bl_reg(INTEL_BLC_PWM_PCH_CTL2);
    if (ctl2_r == 0 || *ctl2_r == 0xFFFFFFFFu) return -1;
    *ctl2_r = (g_bl_max << 16) | (level & INTEL_BLM_DUTY_MASK);
    bl_posting_read(ctl2_r);
    ctl1_r = bl_reg(INTEL_BLC_PWM_PCH_CTL1);
    if (ctl1_r != 0) {
      UINT32 ctl1 = *ctl1_r;
      if ((ctl1 & (INTEL_BLM_PCH_OVERRIDE | INTEL_BLM_PCH_ENABLE)) !=
          (INTEL_BLM_PCH_OVERRIDE | INTEL_BLM_PCH_ENABLE)) {
        *ctl1_r = ctl1 | INTEL_BLM_PCH_OVERRIDE | INTEL_BLM_PCH_ENABLE;
        bl_posting_read(ctl1_r);
      }
    }
  } else {
    cpu1_r = bl_reg(INTEL_BLC_PWM_CPU_CTL);
    if (cpu1_r == 0 || *cpu1_r == 0xFFFFFFFFu) return -1;
    *cpu1_r = (*cpu1_r & ~INTEL_BLM_DUTY_MASK) | (level & INTEL_BLM_DUTY_MASK);
    bl_posting_read(cpu1_r);
  }
  g_bl_percent = percent;
  return 0;
}

int intel_backlight_get(void) { return (int)g_bl_percent; }
