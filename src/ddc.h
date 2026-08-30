/*
 * ddc.h - DDC/CI backend selection for brightness.c / volume.c
 *
 * If libddcutil is available, VCP reads/writes happen in-process with a
 * persistent display handle (milliseconds per call, no process spawning).
 * Otherwise the `ddcutil` CLI is launched as before.  Callers of
 * brightness_*() / volume_*() don't care which backend served them: on any
 * library failure those functions retry via the CLI path.
 */

#ifndef DDC_H
#define DDC_H

/* Open a persistent handle to the first detected display (the I2C probe is
 * done once, here).  Returns 1 if the libddcutil backend is active, else 0
 * (CLI fallback).  Safe to call repeatedly; detection happens at most once. */
int ddc_backend_init(void);

/* Raw VCP feature access through whichever backend is active.
 * get: current value, or -1 if unavailable / failed
 * set: 0 on success, -1 otherwise                           */
int ddc_get_vcp(int feature_code);
int ddc_set_vcp(int feature_code, int value);

#endif /* DDC_H */
