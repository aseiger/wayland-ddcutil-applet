/*
 * ddc.c - libddcutil backend for DDC/CI (with stubs when the library is
 * absent at build time, selected via -DDDC_NO_LIB in the Makefile).
 *
 * Threading: exactly one thread performs DDC I/O — the applet's poll worker,
 * under io_mutex.  ddc_backend_init() runs before that thread starts and the
 * synchronous init reads, so no locking is needed here.
 */

#include "ddc.h"

#ifndef DDC_NO_LIB

#include <stdint.h>
#include <stdio.h>

#include <ddcutil_c_api.h>
#include <ddcutil_status_codes.h>
#include <ddcutil_types.h>

static DDCA_Display_Handle g_dh = NULL;   /* open display handle, or inactive */
static int                 g_tried = 0;

int ddc_backend_init(void)
{
    if (g_dh)
        return 1;
    if (!g_tried) {
        g_tried = 1;

        ddca_enable_report_ddc_errors(true);   /* DDC data errors -> stderr */

        /* This monitor's I2C link is occasionally flaky; the library default
         * retry budget proved too tight (a failed write would fall back to a
         * ~400 ms CLI spawn).  Retries only cost time on the failure path. */
        ddca_set_max_tries(DDCA_WRITE_READ_TRIES, 6);
        ddca_set_max_tries(DDCA_WRITE_ONLY_TRIES, 6);

        DDCA_Display_Info_List *dlist = NULL;
        /* Display detection probes the I2C bus once (up to ~a second). */
        ddca_get_display_info_list2(false, &dlist);
        if (dlist && dlist->ct > 0) {
            DDCA_Status rc = ddca_open_display2(dlist->info[0].dref,
                                                /*wait=*/false, &g_dh);
            if (rc != DDCRC_OK)
                g_dh = NULL;
        }
        if (dlist)
            ddca_free_display_info_list(dlist);   /* drefs are persistent */
    }

    fprintf(stderr, "bar_applet: DDC backend = %s\n",
            g_dh ? "libddcutil (in-process)" : "ddcutil CLI (fallback)");
    return g_dh != NULL;
}

int ddc_get_vcp(int feature_code)
{
    if (!g_dh)
        return -1;

    DDCA_Non_Table_Vcp_Value v;
    if (ddca_get_non_table_vcp_value(g_dh,
                                     (DDCA_Vcp_Feature_Code)feature_code,
                                     &v) != DDCRC_OK)
        return -1;

    return ((int)v.sh << 8) | v.sl;   /* 16-bit continuous value */
}

int ddc_set_vcp(int feature_code, int value)
{
    if (!g_dh || value < 0)
        return -1;
    if (value > 0xFFFF)
        value = 0xFFFF;

    DDCA_Status rc = ddca_set_non_table_vcp_value(
            g_dh,
            (DDCA_Vcp_Feature_Code)feature_code,
            (uint8_t)(value >> 8),
            (uint8_t)(value & 0xFF));

    /* DDCRC_VERIFY: the monitor accepted the write but read-back mismatched —
     * treat as success rather than retrying through the slow CLI path. */
    return (rc == DDCRC_OK || rc == DDCRC_VERIFY) ? 0 : -1;
}

#else /* ---- build without libddcutil: force the CLI fallback everywhere ---- */

int ddc_backend_init(void) { return 0; }

int ddc_get_vcp(int feature_code)
{
    (void)feature_code;
    return -1;
}

int ddc_set_vcp(int feature_code, int value)
{
    (void)feature_code;
    (void)value;
    return -1;
}

#endif /* DDC_NO_LIB */
