/*
 * dimctl_client.h - talk to the dimctl overlay daemon.
 *
 * dimctl paints a fullscreen layer-shell surface that multiplies everything
 * under it, which is how we dim past the panel's backlight floor (the Pi 5's
 * vc4 pipeline has no GAMMA_LUT, so gamma-based dimming is not an option).
 * Source lives in this repo: see dimctl/README.md.
 */

#ifndef DIMCTL_CLIENT_H
#define DIMCTL_CLIENT_H

/*
 * Set the overlay level, percent in 0.1..100 (100 == no dimming).
 * Percent >= DIMCTL_OFF_AT parks the overlay instead: the surfaces go away so
 * the compositor can scan out directly, but the daemon stays up -- paying a
 * fresh spawn every time the slider dips below the backlight floor is exactly
 * the lag you feel there.
 *
 * Spawns the daemon through the `dimctl` CLI if the socket is not there.
 * Returns 0 on success, -1 if the daemon could not be reached.
 */
int dimctl_set_percent(double percent);

/* Park: remove the surfaces but leave the daemon listening, so the next level
 * re-shows instantly.  Never spawns a daemon (there is nothing to show), and
 * reports success when nothing is running -- that already is parked. */
int dimctl_park(void);

/* Remove the overlay (equivalent to dimctl_set_percent(100)). */
int dimctl_off(void);

/* 1 if the daemon answers, 0 otherwise. */
int dimctl_ping(void);

#endif /* DIMCTL_CLIENT_H */
