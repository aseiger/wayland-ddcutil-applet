/*
 * dimap.c - extended brightness mapping (see dimap.h).
 *
 * Model:
 *   backlight floor b   relative light output at DDC value 0 (0 < b < 1)
 *   minimum luminance m darkest we can achieve (backlight 0 + overlay floor)
 *
 *   lum(pos)  = exp( -(1 - pos/100) * ln(1/m) )        log-uniform in light
 *   split:    lum >= b -> ddc = 100*(lum-b)/(1-b), overlay = 1
 *             lum <  b -> ddc = 0,                  overlay = lum/b
 *
 * The DDC leg assumes backlight output is roughly linear in the VCP value
 * between b and 1, which is close enough for this panel; the perceptual
 * shaping comes from the exponential in pos, not from that assumption.
 */

#include "dimap.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define DEFAULT_BACKLIGHT_FLOOR 0.25   /* light at DDC 0, fraction of max */
#define DEFAULT_MIN_LUMINANCE   0.02   /* darkest we ever go              */
#define OVERLAY_FLOOR           0.004  /* dimctl's own alpha resolution    */
#define DEFAULT_POS_MIN         40.0   /* bottom of the slider (see dim_pos_min) */
#define DEFAULT_LINK_KNEE       10.0   /* LCD duty at the backlight/overlay crossover */

static double g_floor = DEFAULT_BACKLIGHT_FLOOR;   /* b */
static double g_min   = DEFAULT_MIN_LUMINANCE;     /* m */
static double g_range;                             /* ln(1/m) */
static double g_pos_min = DEFAULT_POS_MIN;         /* slider floor */
static double g_link_knee = DEFAULT_LINK_KNEE;     /* see dim_link_knee() */
static int    g_ready;

static double
env_double(const char *name, double fallback, double lo, double hi)
{
    const char *s = getenv(name);
    if (!s || !*s)
        return fallback;

    double v = atof(s);
    if (!(v >= lo && v <= hi))       /* also catches NaN */
        return fallback;
    return v;
}

void
dim_init(void)
{
    if (g_ready)
        return;
    g_ready = 1;

    g_floor = env_double("BAR_APPLET_DIM_FLOOR", DEFAULT_BACKLIGHT_FLOOR,
                         0.02, 0.95);
    g_min   = env_double("BAR_APPLET_DIM_MIN", DEFAULT_MIN_LUMINANCE,
                         OVERLAY_FLOOR, 0.5);
    g_pos_min = env_double("BAR_APPLET_DIM_POS_MIN", DEFAULT_POS_MIN,
                           0.0, 95.0);
    g_link_knee = env_double("BAR_APPLET_LINK_KNEE", DEFAULT_LINK_KNEE,
                             DIM_LCD_MIN, 90.0);

    /* The overlay cannot reach below its own alpha floor; keep the slider
     * honest about what is actually achievable. */
    double reachable = g_floor * OVERLAY_FLOOR;
    if (g_min < reachable)
        g_min = reachable;
    if (g_min >= g_floor)          /* no overlay leg at all: clamp sensibly */
        g_min = g_floor * 0.5;

    g_range = log(1.0 / g_min);
}

double
dim_backlight_floor(void)
{
    dim_init();
    return g_floor;
}

double
dim_pos_min(void)
{
    dim_init();
    return g_pos_min;
}

/* Keep a position inside the range the slider can actually show. */
static double
clamp_pos(double pos)
{
    if (!(pos > g_pos_min))  /* also catches NaN */
        return g_pos_min;
    if (pos > DIM_POS_MAX)
        return DIM_POS_MAX;
    return pos;
}

double
dim_lum_for_pos(double pos)
{
    dim_init();

    pos = clamp_pos(pos);

    return exp(-(1.0 - pos / DIM_POS_MAX) * g_range);
}

double
dim_pos_for_lum(double lum)
{
    dim_init();

    if (lum < g_min)  lum = g_min;
    if (lum > 1.0)    lum = 1.0;

    return clamp_pos(DIM_POS_MAX * (1.0 - log(1.0 / lum) / g_range));
}

void
dim_split(double lum, int *ddc_out, double *overlay_out)
{
    dim_init();

    if (lum > 1.0)  lum = 1.0;
    if (lum < 0.0)  lum = 0.0;

    if (lum >= g_floor) {
        double d = 100.0 * (lum - g_floor) / (1.0 - g_floor);
        if (d > 100.0) d = 100.0;
        if (d < 0.0)   d = 0.0;
        if (ddc_out)     *ddc_out     = (int)(d + 0.5);
        if (overlay_out) *overlay_out = 1.0;
    } else {
        double o = lum / g_floor;
        if (o < OVERLAY_FLOOR) o = OVERLAY_FLOOR;
        if (o > 1.0)           o = 1.0;
        if (ddc_out)     *ddc_out     = 0;
        if (overlay_out) *overlay_out = o;
    }
}

int
dim_ddc_for_pos(double pos)
{
    int ddc;
    double o;
    dim_split(dim_lum_for_pos(pos), &ddc, &o);
    return ddc;
}

double
dim_overlay_for_pos(double pos)
{
    int ddc;
    double o;
    dim_split(dim_lum_for_pos(pos), &ddc, &o);
    return o;
}

double
dim_pos_for_ddc_overlay(int ddc, double overlay)
{
    dim_init();

    if (ddc < 0)   ddc = 0;
    if (ddc > 100) ddc = 100;
    if (overlay <= 0.0 || overlay > 1.0) overlay = 1.0;

    double b   = g_floor + (1.0 - g_floor) * ((double)ddc / 100.0);
    double lum = b * overlay;

    return dim_pos_for_lum(lum);
}

double
dim_link_knee(void)
{
    dim_init();
    return g_link_knee;
}

/*
 * Overlay value at the bottom of the slider: how far the overlay leg actually
 * reaches.  1.0 means the slider never enters it (floor set above the
 * crossover), in which case the backlight leg owns the whole link.
 */
static double
overlay_at_bottom(void)
{
    return dim_overlay_for_pos(g_pos_min);
}

double
dim_lcd_for_pos(double pos)
{
    dim_init();

    int    ddc;
    double ovl;
    dim_split(dim_lum_for_pos(pos), &ddc, &ovl);

    double b    = (double)ddc / 100.0;            /* backlight fraction */
    double omin = overlay_at_bottom();

    if (omin >= 1.0 - 1e-6)                       /* no overlay leg in range */
        return DIM_LCD_MIN + (DIM_LCD_MAX - DIM_LCD_MIN) * b;

    /* How far down the overlay leg we have come: 1 at the crossover, 0 at the
     * bottom of the main bar. */
    double onorm = (ovl - omin) / (1.0 - omin);
    if (onorm < 0.0) onorm = 0.0;
    if (onorm > 1.0) onorm = 1.0;

    /* Backlight leg carries (LCD_MAX - knee) of the bar, overlay leg only
     * (knee - LCD_MIN).  Both halves meet at knee, so it is continuous. */
    return DIM_LCD_MIN + (g_link_knee - DIM_LCD_MIN) * onorm
                       + (DIM_LCD_MAX - g_link_knee) * b;
}

double
dim_pos_for_lcd(double duty)
{
    dim_init();

    if (duty <= DIM_LCD_MIN) return g_pos_min;
    if (duty >= DIM_LCD_MAX) return DIM_POS_MAX;

    double omin   = overlay_at_bottom();
    int    no_ovl = (omin >= 1.0 - 1e-6);

    if (duty >= g_link_knee || no_ovl) {
        /* backlight leg: rebuild the luminance directly rather than routing
         * through an integer DDC value, which would quantize the answer */
        double denom = no_ovl ? (DIM_LCD_MAX - DIM_LCD_MIN)
                              : (DIM_LCD_MAX - g_link_knee);
        double base  = no_ovl ? DIM_LCD_MIN : g_link_knee;
        double b     = (duty - base) / denom;

        return dim_pos_for_lum(g_floor + (1.0 - g_floor) * b);
    }

    /* overlay leg: duty LCD_MIN..knee maps to the bottom of the bar */
    double onorm = (duty - DIM_LCD_MIN) / (g_link_knee - DIM_LCD_MIN);
    double ovl   = omin + onorm * (1.0 - omin);

    return dim_pos_for_ddc_overlay(0, ovl);
}

/* ------------------------------------------------------------------ */
/*  Persistence                                                        */
/* ------------------------------------------------------------------ */

const char *
dim_state_dir(void)
{
    static char dir[300];
    if (dir[0])
        return dir;

    char base[256];
    const char *cache = getenv("XDG_CACHE_HOME");
    if (cache && *cache) {
        snprintf(base, sizeof(base), "%s", cache);
    } else {
        const char *home = getenv("HOME");
        snprintf(base, sizeof(base), "%s/.cache", home ? home : "/tmp");
    }

    /* mkdir both levels: XDG_CACHE_HOME may not exist yet (fresh session, or a
     * test pointing it somewhere new), and mkdir() creates one level only. */
    mkdir(base, 0777);

    snprintf(dir, sizeof(dir), "%s/bar_applet", base);
    mkdir(dir, 0777);

    return dir;
}

static const char *
state_path(void)
{
    static char path[512];
    if (!path[0])
        snprintf(path, sizeof(path), "%s/pos", dim_state_dir());
    return path;
}

int
dim_load_pos(double *pos)
{
    dim_init();

    FILE *f = fopen(state_path(), "r");
    if (!f)
        return -1;

    double v = -1.0;
    int got = (fscanf(f, "%lf", &v) == 1);
    fclose(f);

    if (!got || !(v >= 0.0) || v > DIM_POS_MAX)
        return -1;

    if (pos) *pos = clamp_pos(v);
    return 0;
}

void
dim_save_pos(double pos)
{
    dim_init();

    if (!(pos >= 0.0)) return;
    if (pos > DIM_POS_MAX) pos = DIM_POS_MAX;

    /* Write-and-rename so a crash can't leave a truncated file. */
    char tmp[560];
    snprintf(tmp, sizeof(tmp), "%s.tmp", state_path());

    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "%.4f\n", pos);
    fclose(f);
    rename(tmp, state_path());
}
