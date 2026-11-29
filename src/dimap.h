/*
 * dimap.h - extended brightness mapping for the main display.
 *
 * The panel's own backlight (DDC/CI VCP 0x10) has a hard floor set by the
 * vendor, and only 101 values.  This maps one slider position onto the two
 * dimming mechanisms available on this hardware:
 *
 *   pos 100 ->  floor      backlight (DDC) only, best quality, saves power
 *   pos floor -> 0          backlight pinned at 0 + compositor overlay
 *
 * Position is log-uniform in light output, so every step of the slider is an
 * equal *ratio* of light -- i.e. equal perceived change, which linear 0-100
 * DDC values are not.
 *
 * Slider position is expressed in "percent" (0..100) with fractional values,
 * so the UI keeps a familiar scale while carrying ~400x the resolution of a
 * DDC-only slider.
 */

#ifndef DIMAP_H
#define DIMAP_H

/* Slider bounds as presented to the user. */
#define DIM_POS_MAX 100.0

/*
 * Read tunables from the environment (optional):
 *   BAR_APPLET_DIM_FLOOR    relative light at DDC=0        (default 0.25)
 *   BAR_APPLET_DIM_MIN      darkest achievable luminance   (default 0.02)
 *   BAR_APPLET_DIM_POS_MIN  bottom of the slider, in position units
 *                           (default 40 -- about 9.6% of full light, so the
 *                           bar cannot be dragged to a black screen)
 * Idempotent; call once at startup.
 */
void dim_init(void);

/* Bottom of the usable slider range (dim_init() first).  The mapping curve is
 * still anchored at 0..100 so the "panel min" mark does not move when this
 * changes; positions below it are simply unreachable and get clamped up. */
double dim_pos_min(void);

/* pos (0..DIM_POS_MAX) -> relative luminance (DIM_MIN .. 1.0) */
double dim_lum_for_pos(double pos);

/* inverse of dim_lum_for_pos, clamped to 0..DIM_POS_MAX */
double dim_pos_for_lum(double lum);

/* Split a target luminance into the two mechanisms.
 * ddc_out     0..100  backlight value written over DDC/CI
 * overlay_out 0.0..1.0 compositor overlay level (1.0 == no overlay) */
void dim_split(double lum, int *ddc_out, double *overlay_out);

/* Convenience: the two components for one slider position. */
int    dim_ddc_for_pos(double pos);
double dim_overlay_for_pos(double pos);

/* Inverse split, used to mirror an externally-changed backlight (panel OSD,
 * another tool) into a slider position while keeping the current overlay. */
double dim_pos_for_ddc_overlay(int ddc, double overlay);

/* Relative light output at DDC=0, for tooltips / diagnostics. */
double dim_backlight_floor(void);

/* ------------------------------------------------------------------ */
/*  Linking the SPI LCD to the main display                            */
/* ------------------------------------------------------------------ */

/* Bounds of the LCD duty slider (see bar_applet). */
#define DIM_LCD_MIN 1.0     /* never 0: duty 0 looks like a dead panel */
#define DIM_LCD_MAX 100.0

/*
 * Linked mapping: the LCD follows the main display, but *not* uniformly along
 * the slider -- it follows the two dimming legs in proportion to what they are.
 *
 *   backlight leg (DDC)   strong link:  duty = knee + (100 - knee) * (ddc/100)
 *   overlay leg (below the panel's floor)   tiny nudge: duty = LCD_MIN .. knee
 *
 * So dragging through the DDC range walks the LCD over nearly its whole bar,
 * and once the panel bottoms out and only the compositor overlay is left, the
 * LCD creeps across its bottom few percent instead of being dragged to black
 * by a leg that is really 25% -> 6.5% of light.
 *
 * Continuous and monotone at the crossover (both halves meet at `knee`).
 *
 *   BAR_APPLET_LINK_KNEE  duty at the crossover = how much of the LCD's range
 *                         the overlay leg gets    (default 10)
 */
double dim_lcd_for_pos(double pos);

/* Inverse: main slider position for an LCD duty the user set directly. */
double dim_pos_for_lcd(double duty);

/* Duty the link passes through at the backlight/overlay crossover. */
double dim_link_knee(void);

/* Persisted slider position.  dim_load_pos returns 0 and fills *pos when a
 * saved value exists, -1 otherwise.  A saved value below dim_pos_min() is
 * clamped up, so an old file cannot put the bar out of range. */
int  dim_load_pos(double *pos);
void dim_save_pos(double pos);

/* Directory holding this applet's small state files (created on demand). */
const char *dim_state_dir(void);

#endif /* DIMAP_H */
