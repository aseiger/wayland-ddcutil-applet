/*
 * dimap_check.c - exercise the extended brightness mapping (see dimap.h).
 *
 * Build & run:
 *   make dimap-check
 *
 * Checks monotonicity and continuity of pos -> (DDC, overlay), verifies the
 * endpoints and the slider floor, round-trips pos <-> (DDC, overlay), and
 * round-trips persistence in a throwaway cache dir.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/dimap.h"

/* Tolerance for the pos <-> (DDC, overlay) round trip, in position units.
 * The DDC leg is an integer, so one step near the crossover costs a little. */
#define SPLIT_TOL 1.5

int main(void)
{
    /* Keep persistence out of the real ~/.cache. */
    setenv("XDG_CACHE_HOME", "/tmp/dimap_check_cache", 1);
    unlink("/tmp/dimap_check_cache/bar_applet/pos");

    dim_init();

    double pmin = dim_pos_min();
    int fails = 0;

    printf("slider range                     = %.2f .. %.2f\n", pmin, DIM_POS_MAX);
    printf("backlight floor (light at DDC=0) = %.3f\n", dim_backlight_floor());
    printf("panel-min mark                   = %.2f\n",
           dim_pos_for_lum(dim_backlight_floor()));
    printf("darkest reachable (slider min)   = %.4f of full light\n\n",
           dim_lum_for_pos(pmin));

    printf("%7s %9s %6s %9s\n", "pos", "luminance", "DDC", "overlay");

    double prev_lum = -1.0;
    int    prev_ddc = -1;

    for (int i = 0; i <= 400; i++) {          /* pmin .. 100 in quarter steps */
        double pos = pmin + (DIM_POS_MAX - pmin) * i / 400.0;
        double lum = dim_lum_for_pos(pos);
        int    ddc = dim_ddc_for_pos(pos);
        double ovl = dim_overlay_for_pos(pos);

        if (lum < prev_lum) { printf("FAIL: luminance not monotonic at %.2f\n", pos); fails++; }
        if (ddc < prev_ddc) { printf("FAIL: DDC not monotonic at %.2f\n", pos);       fails++; }
        prev_lum = lum; prev_ddc = ddc;

        double back = dim_pos_for_lum(lum);
        if (fabs(back - pos) > 0.01) {
            printf("FAIL: pos/lum inverse mismatch at %.2f (got %.3f)\n", pos, back);
            fails++;
        }

        double back2 = dim_pos_for_ddc_overlay(ddc, ovl);
        if (fabs(back2 - pos) > SPLIT_TOL) {
            printf("FAIL: split/invert mismatch at %.2f -> ddc=%d ovl=%.4f -> %.3f\n",
                   pos, ddc, ovl, back2);
            fails++;
        }

        if (i % 25 == 0)
            printf("%7.2f %9.4f %6d %9.4f\n", pos, lum, ddc, ovl);
    }

    /* top end */
    if (fabs(dim_lum_for_pos(DIM_POS_MAX) - 1.0) > 1e-9) {
        printf("FAIL: pos 100 must be full luminance\n"); fails++;
    }
    if (dim_ddc_for_pos(DIM_POS_MAX) != 100) {
        printf("FAIL: pos 100 must command DDC 100\n");   fails++;
    }

    /* the floor: below it nothing may go darker, and nothing may be reported */
    if (fabs(dim_lum_for_pos(0.0) - dim_lum_for_pos(pmin)) > 1e-9) {
        printf("FAIL: pos 0 must clamp to the slider floor\n"); fails++;
    }
    if (dim_pos_for_lum(0.0) < pmin - 1e-9) {
        printf("FAIL: dim_pos_for_lum(0) escaped below the floor: %.3f\n",
               dim_pos_for_lum(0.0)); fails++;
    }
    if (dim_pos_for_ddc_overlay(0, 0.001) < pmin - 1e-9) {
        printf("FAIL: an external DDC 0 mirrored below the floor: %.3f\n",
               dim_pos_for_ddc_overlay(0, 0.001)); fails++;
    }

    /* linked mapping: the backlight leg should carry almost all of the link,
     * the overlay leg only a nudge (that is the point of the knee). */
    double knee = dim_link_knee();
    double xover = dim_pos_for_lum(dim_backlight_floor());   /* "panel min" mark */

    if (fabs(dim_lcd_for_pos(pmin) - DIM_LCD_MIN) > 1e-6) {
        printf("FAIL: linked LCD must sit at its floor when the main bar does\n");
        fails++;
    }
    if (fabs(dim_lcd_for_pos(DIM_POS_MAX) - DIM_LCD_MAX) > 1e-6) {
        printf("FAIL: linked LCD must be full when the main bar is\n"); fails++;
    }
    if (fabs(dim_lcd_for_pos(xover) - knee) > 0.5) {
        printf("FAIL: link must pass through knee %.1f at the crossover, got %.2f\n",
               knee, dim_lcd_for_pos(xover)); fails++;
    }

    double leg_overlay = fabs(dim_lcd_for_pos(xover) - dim_lcd_for_pos(pmin));
    double leg_ddc     = fabs(dim_lcd_for_pos(DIM_POS_MAX) - dim_lcd_for_pos(xover));
    printf("link travel: backlight leg %.0f duty points, overlay leg %.1f\n",
           leg_ddc, leg_overlay);
    if (leg_overlay > knee + 1e-6) {
        printf("FAIL: overlay leg must stay inside the knee (%.1f), got %.1f\n",
               knee, leg_overlay); fails++;
    }
    if (leg_ddc < DIM_LCD_MAX - knee - 1e-6) {
        printf("FAIL: backlight leg should own %0.f duty points, got %.1f\n",
               DIM_LCD_MAX - knee, leg_ddc); fails++;
    }

    double prev_duty = -1.0;
    for (int i = 0; i <= 280; i++) {
        double pos  = pmin + (DIM_POS_MAX - pmin) * i / 280.0;
        double duty = dim_lcd_for_pos(pos);

        if (duty < prev_duty) { printf("FAIL: link not monotonic at %.2f\n", pos); fails++; }

        /* no cliff anywhere.  The cap is generous because near the top of the
         * bar one slider step covers several DDC values (light changes fast
         * there); the crossover check below is the one that really matters. */
        if (prev_duty >= 0.0 && duty - prev_duty > 2.5) {
            printf("FAIL: link jumps %.2f duty points at pos %.2f\n",
                   duty - prev_duty, pos); fails++;
        }
        prev_duty = duty;

        /* Round trip on the duty the applet actually sends (an integer).  The
         * backlight leg is allowed ~1 position unit because the link passes
         * through the panel's integer VCP value; the overlay leg only has
         * ~knee-1 duty points across the whole leg, so it is coarser. */
        double back = dim_pos_for_lcd(round(duty));
        double tol  = (pos < xover) ? 4.5 : 1.0;
        if (fabs(back - pos) > tol) {
            printf("FAIL: link round trip at %.2f -> duty %.1f -> pos %.3f (tol %.1f)\n",
                   pos, duty, back, tol);
            fails++;
        }
    }

    /* the two legs must meet without a step: same duty either side of the mark */
    double d_below = dim_lcd_for_pos(xover - 0.25);
    double d_above = dim_lcd_for_pos(xover + 0.25);
    if (fabs(d_above - d_below) > 1.5) {
        printf("FAIL: link has a cliff at the crossover: %.2f -> %.2f\n",
               d_below, d_above); fails++;
    }

    /* out-of-range duties clamp rather than escaping the bar */
    if (dim_pos_for_lcd(-50.0) < pmin - 1e-9 ||
        dim_pos_for_lcd(9999.0) > DIM_POS_MAX + 1e-9) {
        printf("FAIL: dim_pos_for_lcd did not clamp\n"); fails++;
    }

    /* persistence: round trip, then an out-of-range file must clamp up */
    dim_save_pos(pmin + 7.25);
    double got = -1.0;
    if (dim_load_pos(&got) != 0 || fabs(got - (pmin + 7.25)) > 1e-6) {
        printf("FAIL: persistence round trip (got %.4f)\n", got); fails++;
    }
    FILE *f = fopen("/tmp/dimap_check_cache/bar_applet/pos", "w");
    if (f) { fprintf(f, "0.0\n"); fclose(f); }
    got = -1.0;
    if (dim_load_pos(&got) != 0 || fabs(got - pmin) > 1e-9) {
        printf("FAIL: saved 0.0 should clamp up to the floor (got %.4f)\n", got);
        fails++;
    }

    printf("\n%s (%d failures)\n", fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
