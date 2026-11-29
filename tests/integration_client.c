/*
 * integration_client.c - test driver for the lcdstats daemon client.
 *
 * Links against the REAL src/lcdstats.c (the same code that ships in the
 * bar applet) and exposes it as a line-oriented command protocol so an
 * external test harness (tests/test_ipc_integration.py, running the real
 * Python display_server.DisplayControlServer on a private socket via
 * LCDSTATS_SOCK_PATH) can drive the C client and assert on both sides.
 *
 * Build (from the bar_applet project root):
 *   gcc -Wall -Wextra -O2 -pthread -Isrc \
 *       tests/integration_client.c src/lcdstats.c -o build/integration_client
 *
 * Protocol: one command per stdin line; each command prints exactly one
 * result line to stdout.  Values are "key=value" pairs separated by spaces.
 * String values containing whitespace/control chars use | as field joiner
 * and escape '\\' -> "\\\\" , '|' -> "\\|" .
 *
 * Commands:
 *   init                          start the client (lcdstats_init + callback)
 *   wait_state <0|1> <ms>         block until connection state matches, or timeout
 *   status                        dump cached lcdstats_status_t
 *   get_status_request            send get_status, read+parse response
 *   send_brightness <v>           lcdstats_send_brightness(v)
 *   send_lcd_brightness <v>       lcdstats_send_lcd_brightness(v)
 *   send_volume <v>               lcdstats_send_volume(v)
 *   send_view <v>                 lcdstats_send_view(v)
 *   send_sdr_tune <hz>            lcdstats_send_sdr_tune(hz) (signed delta Hz)
 *   send_sdr_gain <db>            lcdstats_send_sdr_gain(db) (signed delta dB,
 *                                 decimal point accepted, e.g. -0.5)
 *   send_sdr_set_freq <hz>        lcdstats_send_sdr_set_freq(hz) (absolute Hz)
 *   send_sdr_set_bw <rate>        lcdstats_send_sdr_set_bandwidth(rate S/s)
 *   send_sdr_agc <0|1>            lcdstats_send_sdr_agc(on)
 *   cycle_view                    replicate the applet's view-cycle button:
 *                                 read status, next=(view+1)%count (server
 *                                 registry, legacy fallback 2), send, then
 *                                 re-request status and resolve the label
 *                                 exactly like update_view_button_label().
 *   close                         lcdstats_close()
 *   quit                          exit(0)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lcdstats.h"

/* Mirrors BarAppletWidget::LEGACY_VIEW_COUNT in bar_applet.cpp. */
#define LEGACY_VIEW_COUNT 2

static volatile int g_connected = 0;

static void on_connect(int connected, gpointer user_data)
{
    (void)user_data;
    g_connected = connected;
}

/* Escape a string for inclusion in one result line. */
static void escape_into(char *out, size_t out_size, const char *in)
{
    size_t o = 0;
    while (*in && o + 4 < out_size) {
        switch (*in) {
            case '\\': out[o++] = '\\'; out[o++] = '\\'; break;
            case '|':  out[o++] = '\\'; out[o++] = '|';  break;
            case ' ':  out[o++] = '\\'; out[o++] = 's';  break; /* field sep */
            case '\n': out[o++] = '\\'; out[o++] = 'n';  break;
            case '\t': out[o++] = '\\'; out[o++] = 't';  break;
            default:   out[o++] = *in;
        }
        in++;
    }
    out[o] = '\0';
}

static void print_status(void)
{
    char views[1024];
    char namebuf[64];
    size_t off = 0;
    int i;

    lcdstats_status_t st = lcdstats_get_status();

    views[0] = '\0';
    for (i = 0; i < st.view_count && i < LCDSTATS_MAX_VIEWS; i++) {
        escape_into(namebuf, sizeof(namebuf), st.view_names[i]);
        if (off > 0)
            off += (size_t)(snprintf(views + off, sizeof(views) - off, "|"));
        off += (size_t)(snprintf(views + off, sizeof(views) - off, "%s", namebuf));
    }

    if (st.has_sdr)
        printf("brightness=%d lcd_brightness=%d volume=%d view=%d view_count=%d views=%s sdr=1 center_hz=%.0f gain_db=%.4g rate_sps=%ld agc=%d\n",
               st.brightness, st.lcd_brightness, st.volume, st.view,
               st.view_count, views, st.sdr_center_hz, (double)st.sdr_gain_db,
               st.sdr_rate_sps, st.sdr_agc);
    else
        printf("brightness=%d lcd_brightness=%d volume=%d view=%d view_count=%d views=%s sdr=0\n",
               st.brightness, st.lcd_brightness, st.volume, st.view,
               st.view_count, views);
}

/*
 * Replicates BarAppletWidget::on_view_cycle_clicked_cb() +
 * update_view_button_label() so the applet's view-cycling semantics are
 * exercised without GTK.  Prints:
 *   ok=1 sent=<next> view=<final> label=<name-or-ViewN>
 */
static void cycle_view(void)
{
    lcdstats_status_t st = lcdstats_get_status();

    int view = (st.view >= 0) ? st.view : -1;
    if (view < 0)
        view = 0;

    int count = (st.view_count >= 1) ? st.view_count : LEGACY_VIEW_COUNT;
    int next = (view + 1) % count;

    if (lcdstats_send_view(next) != 0) {
        printf("ok=0 sent=-1 view=%d label=\n", view);
        return;
    }

    int req_ok = (lcdstats_get_status_request() == 0);
    if (!req_ok) {
        /* No fresh status arrived — report it instead of trusting the cache. */
        printf("ok=1 sent=%d view=-2 label=req_failed\n", next);
        return;
    }

    st = lcdstats_get_status();
    int final = (st.view >= 0) ? st.view : next;

    char label[64];
    const char *name = NULL;
    if (st.view_count > final && st.view_names[final][0] != '\0')
        name = st.view_names[final];
    if (!name) {
        snprintf(label, sizeof(label), "View %d", final);
        name = label;
    }

    char escaped[128];
    escape_into(escaped, sizeof(escaped), name);
    printf("ok=1 sent=%d view=%d label=%s\n", next, final, escaped);
}

int main(void)
{
    char line[256];

    setvbuf(stdout, NULL, _IOLBF, 0); /* line-buffered even when piped */

    while (fgets(line, sizeof(line), stdin)) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        if (line[0] == '\0' || line[0] == '#')
            continue;

        if (strcmp(line, "init") == 0) {
            lcdstats_set_connect_callback(on_connect, NULL);
            printf("ok=%d\n", lcdstats_init() == 0 ? 1 : 0);

        } else if (strncmp(line, "wait_state ", 11) == 0) {
            int want;
            long timeout_ms;
            if (sscanf(line + 11, "%d %ld", &want, &timeout_ms) != 2) {
                printf("ok=0\n");
                continue;
            }
            long waited = 0;
            while ((g_connected != want) && waited < timeout_ms) {
                usleep(20 * 1000);
                waited += 20;
            }
            printf("state=%d elapsed_ms=%ld\n", g_connected, waited);

        } else if (strcmp(line, "status") == 0) {
            print_status();

        } else if (strcmp(line, "get_status_request") == 0) {
            printf("ok=%d\n", lcdstats_get_status_request() == 0 ? 1 : 0);

        } else if (strncmp(line, "send_brightness ", 16) == 0) {
            printf("ok=%d\n", lcdstats_send_brightness(atoi(line + 16)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_lcd_brightness ", 20) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_lcd_brightness(atoi(line + 20)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_volume ", 12) == 0) {
            printf("ok=%d\n", lcdstats_send_volume(atoi(line + 12)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_view ", 10) == 0) {
            printf("ok=%d\n", lcdstats_send_view(atoi(line + 10)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_sdr_tune ", 14) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_sdr_tune(atol(line + 14)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_sdr_gain ", 14) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_sdr_gain((double)atof(line + 14)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_sdr_set_freq ", 18) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_sdr_set_freq(atol(line + 18)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_sdr_set_bw ", 16) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_sdr_set_bandwidth(atol(line + 16)) == 0 ? 1 : 0);

        } else if (strncmp(line, "send_sdr_agc ", 13) == 0) {
            printf("ok=%d\n",
                   lcdstats_send_sdr_agc(atoi(line + 13)) == 0 ? 1 : 0);

        } else if (strcmp(line, "cycle_view") == 0) {
            cycle_view();

        } else if (strcmp(line, "close") == 0) {
            lcdstats_close();
            g_connected = 0;
            printf("ok=1\n");

        } else if (strcmp(line, "quit") == 0) {
            break;

        } else {
            printf("error=unknown_command cmd=%s\n", line);
        }
    }

    return 0;
}
