/**
 * Novus OS - central animation scheduler and motion profile.
 * See nd_anim.h for the contract and graphics/nd_anim_cfg.c for persistence.
 */

#include "kernel.h"
#include "nd_anim.h"

typedef struct {
  UINT8  used;
  UINT8  cat;
  UINT8  pad[2];
  UINT32 id;
  UINT32 start;
  UINT32 dur; /* ticks */
} anim_job_t;

static nd_anim_cfg_t g_cfg = {
  1u,
  (UINT8)ND_ANIM_LEVEL_STANDARD,
  1u,
  1u,
  1u,
  (UINT8)ND_ANIM_PCT_STANDARD,
  {0u, 0u, 0u}
};
static anim_job_t     g_jobs[ND_ANIM_MAX_JOBS];
static nd_anim_stats_t g_stats;
static UINT32         g_now;
static UINT32         g_active;

static const UINT8 g_level_flags[ND_ANIM_LEVEL_COUNT] = {
  0u,
  (1u << ND_ANIM_CAT_WINDOW),
  (1u << ND_ANIM_CAT_WINDOW) | (1u << ND_ANIM_CAT_TRANSITION) |
      (1u << ND_ANIM_CAT_WIDGET),
  (1u << ND_ANIM_CAT_WINDOW) | (1u << ND_ANIM_CAT_TRANSITION) |
      (1u << ND_ANIM_CAT_WIDGET)
};
static const UINT8 g_level_pct[ND_ANIM_LEVEL_COUNT] = {
  ND_ANIM_PCT_OFF, ND_ANIM_PCT_LOW, ND_ANIM_PCT_STANDARD,
  ND_ANIM_PCT_FULL
};

static UINT8 cat_flag_bit(UINT32 cat) {
  return (UINT8)(1u << cat);
}

static UINT8 cfg_flags(const nd_anim_cfg_t *c) {
  UINT8 f = 0u;

  if (c->window != 0u) f |= cat_flag_bit(ND_ANIM_CAT_WINDOW);
  if (c->transition != 0u) f |= cat_flag_bit(ND_ANIM_CAT_TRANSITION);
  if (c->widget != 0u) f |= cat_flag_bit(ND_ANIM_CAT_WIDGET);
  return f;
}

static void cfg_set_flags(nd_anim_cfg_t *c, UINT8 flags) {
  c->window = (flags & cat_flag_bit(ND_ANIM_CAT_WINDOW)) ? 1u : 0u;
  c->transition = (flags & cat_flag_bit(ND_ANIM_CAT_TRANSITION)) ? 1u : 0u;
  c->widget = (flags & cat_flag_bit(ND_ANIM_CAT_WIDGET)) ? 1u : 0u;
}

/* Drop every live job without touching stats; callers account for the
 * cancellation they caused. */
static void jobs_reset(void) {
  memset(g_jobs, 0, sizeof(g_jobs));
  g_active = 0u;
}

static void cancel_all_active(void) {
  UINT32 i;

  for (i = 0u; i < ND_ANIM_MAX_JOBS; i++) {
    if (g_jobs[i].used != 0u) {
      g_jobs[i].used = 0u;
      g_stats.cancelled++;
    }
  }
  g_active = 0u;
}

static void cfg_default(nd_anim_cfg_t *c) {
  c->version = 1u;
  c->level = (UINT8)ND_ANIM_LEVEL_STANDARD;
  c->duration_pct = (UINT8)ND_ANIM_PCT_STANDARD;
  cfg_set_flags(c, g_level_flags[ND_ANIM_LEVEL_STANDARD]);
  c->pad[0] = c->pad[1] = c->pad[2] = 0u;
}

void nd_anim_init(void) {
  cfg_default(&g_cfg);
  jobs_reset();
  memset(&g_stats, 0, sizeof(g_stats));
  g_now = 0u;
}

int nd_anim_reset(void) {
  nd_anim_cfg_t d;
  UINT8 old_flags = cfg_flags(&g_cfg);

  cfg_default(&d);
  if (g_cfg.level == d.level && old_flags == cfg_flags(&d) &&
      g_cfg.duration_pct == d.duration_pct) {
    return 0;
  }
  cancel_all_active();
  g_cfg.level = d.level;
  g_cfg.duration_pct = d.duration_pct;
  cfg_set_flags(&g_cfg, cfg_flags(&d));
  g_cfg.version++;
  return 1;
}

const nd_anim_cfg_t *nd_anim_cfg(void) { return &g_cfg; }
UINT32 nd_anim_version(void) { return g_cfg.version; }
const nd_anim_stats_t *nd_anim_stats(void) { return &g_stats; }
UINT32 nd_anim_active(void) { return g_active; }
UINT32 nd_anim_now(void) { return g_now; }

int nd_anim_apply_cfg(const nd_anim_cfg_t *cfg) {
  UINT8 flags;

  if (cfg == 0 || cfg->level >= ND_ANIM_LEVEL_COUNT ||
      cfg->window > 1u || cfg->transition > 1u || cfg->widget > 1u) {
    return 0;
  }
  flags = cfg_flags(cfg);
  if (cfg->level == (UINT8)ND_ANIM_LEVEL_OFF) {
    if (flags != 0u || cfg->duration_pct != 0u) {
      return 0;
    }
  } else if (cfg->duration_pct < 25u || cfg->duration_pct > 200u) {
    return 0;
  }
  cancel_all_active();
  g_cfg.level = cfg->level;
  g_cfg.duration_pct = cfg->duration_pct;
  cfg_set_flags(&g_cfg, flags);
  g_cfg.version++;
  return 1;
}

int nd_anim_set_level(UINT32 level) {
  UINT8 flags;

  if (level >= (UINT32)ND_ANIM_LEVEL_COUNT) {
    return -1;
  }
  flags = g_level_flags[level];
  if (g_cfg.level == (UINT8)level &&
      cfg_flags(&g_cfg) == flags &&
      g_cfg.duration_pct == g_level_pct[level]) {
    return 0;
  }
  cancel_all_active();
  g_cfg.level = (UINT8)level;
  g_cfg.duration_pct = g_level_pct[level];
  cfg_set_flags(&g_cfg, flags);
  g_cfg.version++;
  return 1;
}

int nd_anim_set_enabled(UINT32 cat, UINT32 on) {
  UINT8 bit;
  UINT8 flags;

  if (cat >= (UINT32)ND_ANIM_CAT_COUNT) {
    return -1;
  }
  if (g_cfg.level == (UINT8)ND_ANIM_LEVEL_OFF) {
    return 0;
  }
  bit = cat_flag_bit(cat);
  flags = cfg_flags(&g_cfg);
  if (((flags & bit) != 0u) == (on != 0u)) {
    return 0;
  }
  if (on != 0u) {
    flags |= bit;
  } else {
    flags &= (UINT8)~bit;
    /* Turning a category off retires its live jobs so callers finish
     * immediately instead of leaving a half-faded window frozen. */
    {
      UINT32 i;
      for (i = 0u; i < ND_ANIM_MAX_JOBS; i++) {
        if (g_jobs[i].used != 0u && g_jobs[i].cat == (UINT8)cat) {
          g_jobs[i].used = 0u;
          g_stats.cancelled++;
          if (g_active > 0u) g_active--;
        }
      }
    }
  }
  cfg_set_flags(&g_cfg, flags);
  g_cfg.version++;
  return 1;
}

int nd_anim_enabled(UINT32 cat) {
  if (cat >= (UINT32)ND_ANIM_CAT_COUNT) {
    return 0;
  }
  if (g_cfg.level == (UINT8)ND_ANIM_LEVEL_OFF || g_cfg.duration_pct == 0u) {
    return 0;
  }
  return (cfg_flags(&g_cfg) & cat_flag_bit(cat)) != 0u ? 1 : 0;
}

UINT32 nd_anim_duration_ms(UINT32 cat, UINT32 base_ms) {
  UINT32 ms;

  if (!nd_anim_enabled(cat) || base_ms == 0u) {
    return 0u;
  }
  ms = (base_ms * (UINT32)g_cfg.duration_pct + 99u) / 100u;
  return (ms == 0u) ? 1u : ms;
}

UINT32 nd_anim_ticks(UINT32 cat, UINT32 base_ms) {
  UINT32 ms = nd_anim_duration_ms(cat, base_ms);
  UINT32 ticks;

  if (ms == 0u) {
    return 0u;
  }
  ticks = (ms + ND_ANIM_TICK_MS - 1u) / ND_ANIM_TICK_MS;
  return (ticks == 0u) ? 1u : ticks;
}

static anim_job_t *find_job(UINT32 id) {
  UINT32 i;

  for (i = 0u; i < ND_ANIM_MAX_JOBS; i++) {
    if (g_jobs[i].used != 0u && g_jobs[i].id == id) {
      return &g_jobs[i];
    }
  }
  return 0;
}

int nd_anim_start(UINT32 id, UINT32 cat, UINT32 base_ms) {
  anim_job_t *j;
  UINT32 ticks;
  UINT32 i;

  if (id == 0u || cat >= (UINT32)ND_ANIM_CAT_COUNT) {
    return 0;
  }
  ticks = nd_anim_ticks(cat, base_ms);
  if (ticks == 0u) {
    g_stats.skipped++;
    return 0;
  }
  j = find_job(id);
  if (j != 0) {
    j->cat = (UINT8)cat;
    j->start = g_now;
    j->dur = ticks;
    g_stats.started++;
    return 1;
  }
  for (i = 0u; i < ND_ANIM_MAX_JOBS; i++) {
    if (g_jobs[i].used == 0u) {
      j = &g_jobs[i];
      j->used = 1u;
      j->cat = (UINT8)cat;
      j->id = id;
      j->start = g_now;
      j->dur = ticks;
      g_active++;
      if (g_active > g_stats.max_active) {
        g_stats.max_active = g_active;
      }
      g_stats.started++;
      return 1;
    }
  }
  g_stats.dropped++;
  return 0;
}

UINT32 nd_anim_progress(UINT32 id) {
  anim_job_t *j = find_job(id);
  UINT32 elapsed;
  UINT32 p;

  if (j == 0) {
    return 1000u;
  }
  elapsed = g_now - j->start;
  if (elapsed >= j->dur) {
    j->used = 0u;
    if (g_active > 0u) g_active--;
    g_stats.completed++;
    return 1000u;
  }
  p = (elapsed * 1000u) / j->dur;
  return (p >= 1000u) ? 999u : p;
}

int nd_anim_cancel(UINT32 id) {
  anim_job_t *j = find_job(id);

  if (j == 0) {
    return 0;
  }
  j->used = 0u;
  if (g_active > 0u) g_active--;
  g_stats.cancelled++;
  return 1;
}

UINT32 nd_anim_clear(void) {
  UINT32 n = g_active;

  cancel_all_active();
  return n;
}

UINT32 nd_anim_tick(void) {
  UINT32 i;

  g_now++;
  for (i = 0u; i < ND_ANIM_MAX_JOBS; i++) {
    anim_job_t *j = &g_jobs[i];

    if (j->used == 0u) {
      continue;
    }
    if ((g_now - j->start) >= j->dur) {
      j->used = 0u;
      if (g_active > 0u) g_active--;
      g_stats.completed++;
    }
  }
  return g_active;
}

UINT32 nd_anim_ease_out(UINT32 p) {
  UINT32 inv;

  if (p >= 1000u) {
    return 1000u;
  }
  inv = 1000u - p;
  return 1000u - (inv * inv * inv) / 1000000u;
}
