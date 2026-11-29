/*
 * dimmer - set display brightness below the hardware floor via
 *          wlr-gamma-control-unstable-v1 (supported by labwc / wlroots).
 *
 * DDC/CI (VCP 0x10) can only move the panel's own backlight, which bottoms
 * out wherever the panel vendor decided.  A gamma LUT is applied in the
 * display pipeline after that, so it keeps dimming past that floor, and it
 * has `gamma_size` (typically 1024) steps per channel instead of DDC's 0-100.
 *
 * Usage:
 *   dimmer <percent> [-o OUTPUT] [-e exponent]   daemonize and dim
 *   dimmer off       [-o OUTPUT]                  restore + exit
 *   dimmer status    [-o OUTPUT]
 *
 * percent is 1-100.  The process stays alive holding the gamma control
 * object (the protocol drops the table when the client disconnects).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wayland-client.h>
#include "wlr-gamma-control-unstable-v1-client-protocol.h"

#define MAX_OUTPUTS 8

struct out_info {
    struct wl_output       *wl;
    char                    name[64];
};

static struct wl_display                 *disp;
static struct zwlr_gamma_control_manager_v1 *mgr;
static struct out_info                    outs[MAX_OUTPUTS];
static int                                n_outs;

static struct zwlr_gamma_control_v1      *ctrl;
static uint32_t                           gamma_size;
static int                                got_size;
static volatile int                       failed;

/* applied level, 0..1000 fixed point (so 45.5% is representable) */
static int            want_permille   = 1000;
static double         exponent        = 1.0;
static char           want_output[64] = "";

/* ------------------------------------------------------------------ */

static void
build_ramp_and_apply(void)
{
    size_t  n   = gamma_size;
    size_t  len = n * 3 * sizeof(uint16_t);
    int     fd  = memfd_create("gamma-table", MFD_CLOEXEC);

    if (fd < 0) {
        perror("memfd_create");
        return;
    }

    uint16_t *tbl = malloc(len);
    if (!tbl) {
        close(fd);
        return;
    }

    double f = want_permille / 1000.0;

    for (size_t i = 0; i < n; i++) {
        /* x is the input level in 0..1; scale by f, with an optional exponent
         * to keep mid-tones from going muddy at low levels. */
        double x = (double)i / (double)(n - 1);
        double v = pow(x, exponent) * f;

        if (v < 0.0) v = 0.0;
        if (v > 1.0) v = 1.0;

        uint16_t u = (uint16_t)(v * 65535.0 + 0.5);

        tbl[i]             = u;   /* R */
        tbl[n + i]         = u;   /* G */
        tbl[2 * n + i]     = u;   /* B */
    }

    if (write(fd, tbl, len) != (ssize_t)len) {
        perror("write gamma table");
        free(tbl);
        close(fd);
        return;
    }
    free(tbl);

    zwlr_gamma_control_v1_set_gamma(ctrl, fd);
    close(fd);
    wl_display_flush(disp);
}

static void
handle_gamma_size(void *data, struct zwlr_gamma_control_v1 *c, uint32_t size)
{
    (void)data; (void)c;
    gamma_size = size;
    got_size   = 1;
    build_ramp_and_apply();
}

static void
handle_failed(void *data, struct zwlr_gamma_control_v1 *c)
{
    (void)data; (void)c;
    failed = 1;
}

static const struct zwlr_gamma_control_v1_listener ctrl_listener = {
    .gamma_size = handle_gamma_size,
    .failed     = handle_failed,
};

/* ------------------------------------------------------------------ */

static void
output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                int32_t w, int32_t h, int32_t subpixel, const char *make,
                const char *model, int32_t transform)
{ (void)d; (void)o; (void)x; (void)y; (void)w; (void)h; (void)subpixel;
  (void)make; (void)model; (void)transform; }

static void
output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h,
            int32_t r)
{ (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }

static void
output_done(void *d, struct wl_output *o)
{ (void)d; (void)o; }

static void
output_scale(void *d, struct wl_output *o, int32_t s)
{ (void)d; (void)o; (void)s; }

static void
output_name(void *d, struct wl_output *o, const char *name)
{
    (void)d;
    for (int i = 0; i < n_outs; i++)
        if (outs[i].wl == o) {
            snprintf(outs[i].name, sizeof(outs[i].name), "%s", name);
            return;
        }
}

static void
output_desc(void *d, struct wl_output *o, const char *desc)
{ (void)d; (void)o; (void)desc; }

static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_desc,
};

static void
registry_global(void *data, struct wl_registry *reg, uint32_t id,
                const char *iface, uint32_t version)
{
    (void)data;

    if (!strcmp(iface, "zwlr_gamma_control_manager_v1")) {
        mgr = wl_registry_bind(reg, id, &zwlr_gamma_control_manager_v1_interface, 1);
    } else if (!strcmp(iface, "wl_output") && n_outs < MAX_OUTPUTS) {
        uint32_t v = version < 4 ? version : 4;   /* v4 adds name */
        struct wl_output *o = wl_registry_bind(reg, id, &wl_output_interface, v);
        outs[n_outs].wl = o;
        outs[n_outs].name[0] = '\0';
        wl_output_add_listener(o, &output_listener, NULL);
        n_outs++;
    }
}

static void
registry_global_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d; (void)r; (void)id; }

static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */

static char *
pidfile_path(const char *out)
{
    static char p[256];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) rt = "/tmp";
    snprintf(p, sizeof(p), "%s/dimmer-%s.pid", rt, out && *out ? out : "any");
    return p;
}

static long
read_pidfile(const char *out)
{
    FILE *f = fopen(pidfile_path(out), "r");
    if (!f) return -1;
    long pid = -1;
    if (fscanf(f, "%ld", &pid) != 1) pid = -1;
    fclose(f);
    return pid;
}

static void
write_pidfile(const char *out, long pid)
{
    FILE *f = fopen(pidfile_path(out), "w");
    if (f) { fprintf(f, "%ld\n", pid); fclose(f); }
}

static int
find_output_index(void)
{
    if (!want_output[0])
        return n_outs ? 0 : -1;
    for (int i = 0; i < n_outs; i++)
        if (!strcmp(outs[i].name, want_output))
            return i;
    return -1;
}

static void
usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s <1-100|off|status> [-o OUTPUT] [-e exponent]\n"
        "  percent may be fractional (e.g. 37.5)\n"
        "  -e exponent >1 holds mid-tones up while dimming (default 1.0)\n",
        argv0);
    exit(2);
}

int
main(int argc, char **argv)
{
    const char *what = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) {
            snprintf(want_output, sizeof(want_output), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "-e") && i + 1 < argc) {
            exponent = atof(argv[++i]);
            if (exponent <= 0.0) exponent = 1.0;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
        } else if (!what) {
            what = argv[i];
        } else {
            usage(argv[0]);
        }
    }
    if (!what) usage(argv[0]);

    /* ---------------- off / status ---------------- */
    if (!strcmp(what, "off") || !strcmp(what, "reset")) {
        long pid = read_pidfile(want_output);
        if (pid > 0 && kill((pid_t)pid, 0) == 0) {
            kill((pid_t)pid, SIGTERM);
            printf("dimmer: restored (%ld)\n", pid);
        } else {
            printf("dimmer: nothing to restore\n");
        }
        return 0;
    }

    double permille_d;
    if (!strcmp(what, "status")) {
        long pid = read_pidfile(want_output);
        if (pid > 0 && kill((pid_t)pid, 0) == 0) { printf("%ld running\n", pid); return 0; }
        printf("not running\n");
        return 1;
    } else {
        char *end = NULL;
        double pct = strtod(what, &end);
        if (end == what || pct <= 0.0) usage(argv[0]);
        permille_d = pct * 10.0;               /* percent -> permille */
        if (permille_d > 1000.0) permille_d = 1000.0;
        want_permille = (int)(permille_d + 0.5);
    }

    /* ---------------- connect ---------------- */
    disp = wl_display_connect(NULL);
    if (!disp) {
        fprintf(stderr, "dimmer: cannot connect to Wayland display\n");
        return 1;
    }

    struct wl_registry *reg = wl_display_get_registry(disp);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(disp);
    wl_display_roundtrip(disp);   /* second pass so wl_output.name arrives */

    if (!mgr) {
        fprintf(stderr, "dimmer: compositor has no wlr-gamma-control\n");
        return 1;
    }

    int idx = find_output_index();
    if (idx < 0) {
        fprintf(stderr, "dimmer: output not found (wanted '%s', %d outputs)\n",
                want_output, n_outs);
        return 1;
    }

    /* Replace any previous instance so only one gamma control is held. */
    long old = read_pidfile(want_output);
    if (old > 0 && kill((pid_t)old, 0) == 0 && (pid_t)old != getpid())
        kill((pid_t)old, SIGTERM);

    ctrl = zwlr_gamma_control_manager_v1_get_gamma_control(mgr, outs[idx].wl);
    zwlr_gamma_control_v1_add_listener(ctrl, &ctrl_listener, NULL);

    while (!got_size && !failed) {
        if (wl_display_dispatch(disp) < 0) break;
    }
    if (!got_size) {
        fprintf(stderr, "dimmer: compositor refused gamma control\n");
        return 1;
    }

    if (!want_output[0])
        snprintf(want_output, sizeof(want_output), "%s", outs[idx].name);

    /* ---------------- daemonize ---------------- */
    if (fork() > 0) {
        printf("dimmer: %s at %.1f%% (gamma table %u entries)\n",
               want_output, want_permille / 10.0, gamma_size);
        return 0;
    }
    setsid();
    write_pidfile(want_output, getpid());

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); dup2(devnull, 2); }

    while (!failed) {
        if (wl_display_dispatch(disp) < 0) break;
    }
    return 0;
}
