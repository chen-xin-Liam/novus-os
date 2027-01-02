/**
 * Novus OS - Liquid Glass material (M8).
 *
 * The iOS 26 look, rebuilt for a software rasteriser with no shaders and no
 * floating point: a panel is a piece of glass over whatever is already on
 * screen, so the background has to be read back, defocused, saturated and
 * tinted before it is written down again.
 *
 * Defocus is the interesting part. A true separable blur needs a copy of the
 * region (megabytes for a full window) and three passes over it; instead the
 * region is averaged onto a coarse cell grid and interpolated back
 * bilinearly. That is a downsample/upsample blur: cheap, allocation-free,
 * and - unlike the acrylic mosaic in nd_glass_rect - it leaves no block
 * boundaries, which is exactly what separates glass from frosted plastic at
 * a glance.
 *
 * The material is deliberately not opaque. Apple's glass keeps the colour
 * behind it and *increases* its saturation (light refracting through the
 * slab concentrates colour instead of greying it out), so the pipeline is
 * blur -> saturation -> tint by a low alpha, and the specular ring is drawn
 * by the caller (nd_round_rim) or by nd_liquid_panel().
 *
 * The cell grid is a static buffer: the compositor may run from a timer
 * interrupt and may not allocate, and one frame is composed at a time, so a
 * single shared grid is safe and costs no heap.
 */

/* NULL: the cell grid is looked up through "is there a destination buffer"
 * checks (nd_liquid_panel(NULL, ...) is legal), and this header is what the
 * freestanding build actually defines it in. nd_lang_dict.c got the same
 * include in the same upstream change; this file was left out, and the build
 * stopped at nd_liquid.c:76 with "'NULL' undeclared". */
#include <stddef.h>

#include "kernel.h"
#include "nd.h"
#include "nd_theme.h"

/* Largest grid a panel can need: 128 x 96 cells is a 1408 x 1056 region at
 * 11 px cells, i.e. more than any single shell surface at 1080p. */
#define LIQ_GW 128
#define LIQ_GH 96

/* Cell size, in pixels. Small surfaces (a pill button) need a finer grid to
 * keep their own curvature; large ones read the same at 11 px and cost a
 * quarter of the samples. */
#define LIQ_CELL_SMALL  6
#define LIQ_CELL_LARGE  11

/* Saturation gain in 1/256: 346 is about 1.35x, the point where a glass slab
 * over a coloured wallpaper starts to look "juicy" without turning neon. */
#define LIQ_SAT         346

static UINT32 g_liq_grid[LIQ_GW * LIQ_GH];

static nd_surface_t *g_liq_backdrop;

void nd_liquid_set_backdrop(nd_surface_t *s)
{
    g_liq_backdrop = s;
}

static UINT32 liq_ramp(UINT32 a, UINT32 b, INT32 num, INT32 den)
{
    if (den <= 0)
        return a;
    return (a * (UINT32)(den - num) + b * (UINT32)num) / (UINT32)den;
}

static UINT32 liq_desktop_px(const nd_surface_t *dst, INT32 x, INT32 y)
{
    if (g_liq_backdrop && g_liq_backdrop->px &&
        x >= 0 && y >= 0 &&
        x < g_liq_backdrop->w && y < g_liq_backdrop->h)
    {
        return nd_get_pixel(g_liq_backdrop, x, y);
    }

    const nd_tokens_t *t = nd_tokens();
    if (!t)
        return ND_RGB(20, 24, 30);

    INT32 h = (dst != NULL) ? (dst->h - 1) : 0;
    UINT32 r = liq_ramp(ND_RED(t->canvas_top),   ND_RED(t->canvas_bottom),   y, h);
    UINT32 g = liq_ramp(ND_GREEN(t->canvas_top), ND_GREEN(t->canvas_bottom), y, h);
    UINT32 b = liq_ramp(ND_BLUE(t->canvas_top),  ND_BLUE(t->canvas_bottom),  y, h);
    return ND_RGB(r, g, b);
}

static UINT32 liq_clamp8(INT32 v)
{
    if (v < 0) return 0u;
    return (v > 255) ? 255u : (UINT32)v;
}

static UINT32 liq_mix8(UINT32 dst, UINT32 src, UINT32 a)
{
    return (dst * (255u - a) + src * a) / 255u;
}

static UINT32 liq_lerp(UINT32 a, UINT32 b, UINT32 t)
{
    return (a * (256u - t) + b * t) >> 8;
}

static void liq_blend_row(nd_surface_t *s, nd_rect_t r, INT32 radius, INT32 y,
                          nd_color_t c, UINT32 a)
{
    INT32 ins = nd_round_row_inset(r, radius, y);
    INT32 w = r.w - ins * 2;

    if (w > 0)
    {
        nd_blend_rect(s, nd_rect(r.x + ins, r.y + y, w, 1), c, (UINT8)a);
    }

    for (INT32 i = 0; i < ins; ++i)
    {
        UINT32 cov = nd_round_pixel_cov(r, radius, r.x + i, r.y + y);
        UINT32 ca = (a * cov) / 64u;
        if (ca == 0u)
            continue;

        nd_blend_rect(s, nd_rect(r.x + i, r.y + y, 1, 1), c, (UINT8)ca);
        nd_blend_rect(s, nd_rect(r.x + r.w - 1 - i, r.y + y, 1, 1), c, (UINT8)ca);
    }
}

static void liq_build_grid(const nd_surface_t *s, nd_rect_t r, INT32 cell,
                           INT32 gw, INT32 gh)
{
    for (INT32 j = 0; j < gh; ++j)
    {
        for (INT32 i = 0; i < gw; ++i)
        {
            INT32 sx = r.x + i * cell - cell / 2;
            INT32 sy = r.y + j * cell - cell / 2;
            UINT32 sr = 0, sg = 0, sb = 0, n = 0;

            for (INT32 yy = 0; yy < cell; yy += 2)
            {
                INT32 py = sy + yy;
                for (INT32 xx = 0; xx < cell; xx += 2)
                {
                    INT32 px = sx + xx;
                    nd_color_t p = liq_desktop_px(s, px, py);
                    sr += ND_RED(p);
                    sg += ND_GREEN(p);
                    sb += ND_BLUE(p);
                    ++n;
                }
            }
            if (n == 0u)
                n = 1u;

            g_liq_grid[j * gw + i] = ND_RGB(sr / n, sg / n, sb / n);
        }
    }
}

void nd_liquid_fill(nd_surface_t *s, nd_rect_t r, INT32 radius,
                    UINT8 tint_alpha)
{
    if (!s || !s->px || nd_rect_empty(r))
        return;

    nd_rect_t area = nd_rect_intersect(r, s->clip);
    if (nd_rect_empty(area))
        return;

    INT32 cell;
    nd_color_t tint;
    INT32 lift;
    if (nd_theme_is_dark())
    {
        tint = ND_RGB(26, 28, 33);
        lift = 10;
    }
    else
    {
        tint = ND_RGB(250, 250, 252);
        lift = 0;
    }

    cell = (r.w < 96 || r.h < 48) ? LIQ_CELL_SMALL : LIQ_CELL_LARGE;
    for (;;)
    {
        INT32 gw = r.w / cell + 2;
        INT32 gh = r.h / cell + 2;
        if ((gw <= LIQ_GW && gh <= LIQ_GH) || cell >= 48)
            break;
        ++cell;
    }

    INT32 gw = r.w / cell + 2;
    INT32 gh = r.h / cell + 2;
    if (gw > LIQ_GW || gh > LIQ_GH)
    {
        nd_round_rect(s, r, radius, tint);
        return;
    }

    liq_build_grid(s, r, cell, gw, gh);

    UINT32 tr = ND_RED(tint);
    UINT32 tg = ND_GREEN(tint);
    UINT32 tb = ND_BLUE(tint);

    for (INT32 y = area.y; y < area.y + area.h; ++y)
    {
        INT32 rel = y - r.y;
        INT32 ins = nd_round_row_inset(r, radius, rel);
        INT32 x0 = r.x + ins;
        INT32 x1 = r.x + r.w - ins;

        if (x0 < area.x) x0 = area.x;
        if (x1 > area.x + area.w) x1 = area.x + area.w;

        INT32 fy = (rel * 256) / cell;
        INT32 j = fy >> 8;
        UINT32 ty = (UINT32)(fy & 255);

        if (j < 0)
        {
            j = 0;
            ty = 0u;
        }
        else if (j > gh - 2)
        {
            j = gh - 2;
            ty = 255u;
        }

        for (INT32 x = x0; x < x1; ++x)
        {
            INT32 fx = ((x - r.x) * 256) / cell;
            INT32 i = fx >> 8;
            UINT32 tx = (UINT32)(fx & 255);

            if (i < 0)
            {
                i = 0;
                tx = 0u;
            }
            else if (i > gw - 2)
            {
                i = gw - 2;
                tx = 255u;
            }

            UINT32 p00 = g_liq_grid[j * gw + i];
            UINT32 p10 = g_liq_grid[j * gw + i + 1];
            UINT32 p01 = g_liq_grid[(j + 1) * gw + i];
            UINT32 p11 = g_liq_grid[(j + 1) * gw + i + 1];

            UINT32 r0 = liq_lerp(ND_RED(p00), ND_RED(p10), tx);
            UINT32 r1 = liq_lerp(ND_RED(p01), ND_RED(p11), tx);
            UINT32 cr = liq_lerp(r0, r1, ty);

            UINT32 g0 = liq_lerp(ND_GREEN(p00), ND_GREEN(p10), tx);
            UINT32 g1 = liq_lerp(ND_GREEN(p01), ND_GREEN(p11), tx);
            UINT32 cg = liq_lerp(g0, g1, ty);

            UINT32 b0 = liq_lerp(ND_BLUE(p00), ND_BLUE(p10), tx);
            UINT32 b1 = liq_lerp(ND_BLUE(p01), ND_BLUE(p11), tx);
            UINT32 cb = liq_lerp(b0, b1, ty);

            INT32 luma = (INT32)((cr * 77u + cg * 150u + cb * 29u) >> 8);
            cr = liq_clamp8(luma + ((INT32)((INT32)cr - luma) * LIQ_SAT) / 256 + lift);
            cg = liq_clamp8(luma + ((INT32)((INT32)cg - luma) * LIQ_SAT) / 256 + lift);
            cb = liq_clamp8(luma + ((INT32)((INT32)cb - luma) * LIQ_SAT) / 256 + lift);

            UINT32 out_r = liq_mix8(cr, tr, tint_alpha);
            UINT32 out_g = liq_mix8(cg, tg, tint_alpha);
            UINT32 out_b = liq_mix8(cb, tb, tint_alpha);
            nd_pixel(s, x, y, ND_RGB(out_r, out_g, out_b));
        }
    }
}

void nd_liquid_sheen(nd_surface_t *s, nd_rect_t r, INT32 radius, UINT8 alpha)
{
    if (!s || nd_rect_empty(r) || alpha == 0u)
        return;

    const nd_color_t c = ND_RGB(0xFF, 0xFF, 0xFF);
    INT32 h = r.h / 3;
    if (h > 30) h = 30;
    if (h < 2)  h = 2;

    for (INT32 y = 0; y < h; ++y)
    {
        UINT32 dy = (UINT32)(h - y);
        UINT32 a = ((UINT32)alpha * dy * dy) / ((UINT32)h * (UINT32)h);
        if (a != 0u)
            liq_blend_row(s, r, radius, y, c, a);
    }
}

void nd_liquid_panel_alpha(nd_surface_t *s, nd_rect_t r, INT32 radius,
                           UINT8 fill_alpha)
{
    int dark = nd_theme_is_dark();
    UINT8 sheen_alpha = (UINT8)(dark ? 46 : 34);
    UINT8 rim_inner = (UINT8)(dark ? 132 : 150);
    UINT8 rim_outer = (UINT8)(dark ? 34 : 54);

    nd_liquid_fill(s, r, radius, fill_alpha);
    nd_liquid_sheen(s, r, radius, sheen_alpha);
    nd_round_rim(s, r, radius, rim_inner, rim_outer);
}

void nd_liquid_panel(nd_surface_t *s, nd_rect_t r, INT32 radius)
{
    int dark = nd_theme_is_dark();
    UINT8 fill_alpha = (UINT8)(dark ? 128 : 118);

    nd_liquid_panel_alpha(s, r, radius, fill_alpha);
}
