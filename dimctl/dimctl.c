/*
 * dimctl - dim the display below the panel's backlight floor.
 *
 * Why not gamma?  The Pi 5's vc4 display pipeline exposes no GAMMA_LUT
 * property on any CRTC, so wlr-gamma-control (redshift/gammastep) can only
 * ever answer "failed", and DDC/CI VCP 0x10 bottoms out at whatever the
 * panel vendor picked as minimum backlight.
 *
 * So: a fullscreen layer-shell surface painted premultiplied black.  The
 * compositor blends  src=0, dst*(1-a)  which is an exact multiply of
 * everything under it -- dimming past the backlight floor, and it gives 256
 * steps on top of DDC's 0-100.
 *
 * Daemon + CLI:
 *   dimctl <percent> [-o OUTPUT]   set level (0.1-100), spawns daemon if needed
 *   dimctl off       [-o OUTPUT]   remove overlay and exit
 *   dimctl park      [-o OUTPUT]   remove overlay, keep the daemon warm
 *   dimctl status    [-o OUTPUT]
 *
 * The surface has an empty input region and keyboard-interactivity none, so
 * clicks and keys pass straight through to whatever is underneath.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define MAX_OUT 4
#define NBUF    2

struct output_ctx {
    struct wl_output       *wl;
    char                    name[64];
    int32_t                 scale;
    int32_t                 mode_w, mode_h;   /* current mode, so the overlay
                                               * can cover reserved strips too */
};

struct overlay {
    struct output_ctx            *oc;
    struct zwlr_layer_surface_v1 *layer;
    struct wl_surface            *surface;
    struct wl_shm_pool           *pool[NBUF];
    struct wl_buffer             *buf[NBUF];
    void                         *mem[NBUF];
    int                           free_[NBUF];
    size_t                        bsz;          /* bytes per buffer */
    int32_t                       w, h;
};

static struct wl_display            *disp;
static struct wl_compositor         *compositor;
static struct wl_shm                *shm;
static struct zwlr_layer_shell_v1   *layer_shell;

static struct output_ctx  outs[MAX_OUT];
static int                n_outs;
static struct overlay     ovl[MAX_OUT];
static int                n_ovl;

static double level = 1.0;              /* relative brightness, 0..1 */
static int    running = 1;
static int    hidden = 0;               /* surfaces torn down, process alive */
static char   want_output[64] = "";

/*
 * A layer surface anchored on all four edges is positioned inside the
 * *usable* area: with wf-panel-pi reserving 28 px at the top, a 1920x1080
 * request lands at y=28 and the panel strip stays at full brightness.  So
 * hang the surface OVERSCAN pixels above the usable area and make it OVERSCAN
 * taller than the mode.  That covers the whole output whichever edge the
 * reservation sits on (panel on top -> y=0; panel on bottom -> y=-OVERSCAN),
 * and the overhang is clipped by the compositor.  Tune with DIMCTL_OVERSCAN.
 */
static int
overscan(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *s = getenv("DIMCTL_OVERSCAN");
        cached = (s && *s) ? atoi(s) : 96;
        if (cached < 0)   cached = 0;
        if (cached > 512) cached = 512;
    }
    return cached;
}

static int
verbose(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *s = getenv("DIMCTL_VERBOSE");
        cached = (s && *s) ? 1 : 0;
    }
    return cached;
}

/* ------------------------------------------------------------------ */
/*  Painting                                                           */
/* ------------------------------------------------------------------ */

static void
buffer_release(void *data, struct wl_buffer *b)
{
    struct overlay *o = data;
    for (int i = 0; i < NBUF; i++)
        if (o->buf[i] == b) o->free_[i] = 1;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static void
paint(struct overlay *o, double lvl)
{
    if (!o->buf[0] || !o->mem[0]) return;
    /* Premultiplied black: A = 1-lvl, RGB = 0.
     * result = src + dst*(1-a) = dst*lvl -> an exact multiply. */
    uint32_t a = (uint32_t)((1.0 - lvl) * 255.0 + 0.5);
    if (a > 255) a = 255;
    const uint32_t px = a << 24;

    int idx = -1;
    for (int i = 0; i < NBUF; i++)
        if (o->free_[i]) { idx = i; break; }
    if (idx < 0) {                       /* both busy: reuse the older one */
        static int rr;
        idx = rr = (rr + 1) % NBUF;
    }

    volatile uint32_t *p = (volatile uint32_t *)o->mem[idx];
    size_t words = o->bsz / 4;
    for (size_t i = 0; i < words; i++)
        p[i] = px;
    o->free_[idx] = 0;

    wl_surface_attach(o->surface, o->buf[idx], 0, 0);
    wl_surface_damage(o->surface, 0, 0, o->w, o->h);
    wl_surface_commit(o->surface);
    wl_display_flush(disp);
}

static void
free_shm(struct overlay *o)
{
    for (int i = 0; i < NBUF; i++) {
        if (o->buf[i]) { wl_buffer_destroy(o->buf[i]); o->buf[i] = NULL; }
        if (o->mem[i] && o->mem[i] != MAP_FAILED) {
            munmap(o->mem[i], o->bsz);
            o->mem[i] = NULL;
        }
        if (o->pool[i]) { wl_shm_pool_destroy(o->pool[i]); o->pool[i] = NULL; }
    }
}

static void
alloc_shm(struct overlay *o)
{
    size_t stride = (size_t)o->w * 4;
    o->bsz = stride * (size_t)o->h;

    for (int i = 0; i < NBUF; i++) {
        int fd = memfd_create("dimctl-shm", MFD_CLOEXEC);
        if (fd < 0) { perror("memfd_create"); return; }
        if (ftruncate(fd, (off_t)o->bsz) < 0) {
            perror("ftruncate"); close(fd); return;
        }

        /* one pool per buffer: works with wl_shm v1, no create_pool_buffer */
        o->pool[i] = wl_shm_create_pool(shm, fd, (int32_t)o->bsz);
        o->buf[i] = wl_shm_pool_create_buffer(o->pool[i], 0, o->w, o->h,
                                              (int32_t)stride,
                                              WL_SHM_FORMAT_ARGB8888);
        wl_buffer_add_listener(o->buf[i], &buffer_listener, o);
        o->free_[i] = 1;

        o->mem[i] = mmap(NULL, o->bsz, PROT_READ | PROT_WRITE, MAP_SHARED,
                         fd, 0);
        close(fd);
    }
}

static void
destroy_overlay(struct overlay *o)
{
    if (o->layer)   { zwlr_layer_surface_v1_destroy(o->layer); o->layer = NULL; }
    if (o->surface) { wl_surface_destroy(o->surface); o->surface = NULL; }
    free_shm(o);
    o->w = o->h = 0;
}

static void
layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial,
                uint32_t width, uint32_t height)
{
    struct overlay *o = data;
    zwlr_layer_surface_v1_ack_configure(l, serial);

    /* We request mode height + overscan, so a real size always arrives; if a
     * compositor clamps it, we still paint whatever it gave us. */
    if ((int32_t)width != o->w || (int32_t)height != o->h || !o->buf[0]) {
        free_shm(o);
        o->w = (int32_t)width;
        o->h = (int32_t)height;
        alloc_shm(o);
    }
    paint(o, level);
    if (verbose())
        fprintf(stderr, "dimctl: configure %ux%u painted at lvl=%.3f\n",
                width, height, level);
}

static void
layer_closed(void *data, struct zwlr_layer_surface_v1 *l)
{ (void)data; (void)l; running = 0; }

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed    = layer_closed,
};

static void
create_overlay(struct output_ctx *oc)
{
    for (int i = 0; i < n_ovl; i++)
        if (ovl[i].oc == oc) return;
    struct overlay *o = &ovl[n_ovl++];
    memset(o, 0, sizeof(*o));
    o->oc = oc;

    o->surface = wl_compositor_create_surface(compositor);
    o->layer = zwlr_layer_shell_v1_get_layer_surface(
        layer_shell, o->surface, oc->wl,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "dimctl");

    zwlr_layer_surface_v1_set_anchor(o->layer,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP  | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);

    /* Ask for the whole mode (0x0 means "whatever is left after exclusive
     * zones", which leaves the panel strip bright) and hang it overscan
     * pixels high so a top reservation cannot push a bright sliver in.
     * See overscan(). */
    int     os = overscan();
    int32_t w  = oc->mode_w ? oc->mode_w : 0;
    int32_t h  = oc->mode_h ? oc->mode_h + os : 0;

    zwlr_layer_surface_v1_set_margin(o->layer, -os, 0, 0, 0);
    zwlr_layer_surface_v1_set_size(o->layer, w, h);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        o->layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

    /* empty input region: every click falls through to what is underneath */
    struct wl_region *empty = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(o->surface, empty);
    wl_region_destroy(empty);

    zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
    wl_surface_commit(o->surface);
}

/* ------------------------------------------------------------------ */
/*  Wayland globals                                                    */
/* ------------------------------------------------------------------ */

static void
output_geometry(void *d, struct wl_output *wo, int32_t x, int32_t y,
                int32_t pw, int32_t ph, int32_t sp, const char *mk,
                const char *md, int32_t tf)
{ (void)d;(void)wo;(void)x;(void)y;(void)pw;(void)ph;(void)sp;(void)mk;(void)md;(void)tf; }

static void
output_mode(void *d, struct wl_output *wo, uint32_t f, int32_t w, int32_t h,
            int32_t r)
{
    (void)d; (void)r;
    if (!(f & WL_OUTPUT_MODE_CURRENT)) return;
    for (int i = 0; i < n_outs; i++)
        if (outs[i].wl == wo) { outs[i].mode_w = w; outs[i].mode_h = h; }
}

static void
output_done(void *d, struct wl_output *wo)
{
    (void)d;
    if (hidden)          /* parked: do not re-show on a mode/geometry event */
        return;
    for (int i = 0; i < n_outs; i++) {
        if (outs[i].wl != wo) continue;
        if (want_output[0] && strcmp(outs[i].name, want_output)) continue;
        create_overlay(&outs[i]);
    }
}

static void
output_scale(void *d, struct wl_output *wo, int32_t s)
{
    (void)d;
    for (int i = 0; i < n_outs; i++)
        if (outs[i].wl == wo) outs[i].scale = s;
}

static void
output_name(void *d, struct wl_output *wo, const char *name)
{
    (void)d;
    for (int i = 0; i < n_outs; i++)
        if (outs[i].wl == wo)
            snprintf(outs[i].name, sizeof(outs[i].name), "%s", name);
}

static void
output_desc(void *d, struct wl_output *wo, const char *s)
{ (void)d;(void)wo;(void)s; }

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done,
    .scale = output_scale, .name = output_name, .description = output_desc,
};

static void
registry_global(void *data, struct wl_registry *reg, uint32_t id,
                const char *iface, uint32_t version)
{
    (void)data;
    if (!strcmp(iface, "wl_compositor"))
        compositor = wl_registry_bind(reg, id, &wl_compositor_interface,
                                      version < 4 ? version : 4);
    else if (!strcmp(iface, "wl_shm"))
        shm = wl_registry_bind(reg, id, &wl_shm_interface, 1);
    else if (!strcmp(iface, "zwlr_layer_shell_v1"))
        layer_shell = wl_registry_bind(reg, id,
                                       &zwlr_layer_shell_v1_interface,
                                       version < 4 ? version : 4);
    else if (!strcmp(iface, "wl_output") && n_outs < MAX_OUT) {
        struct wl_output *o = wl_registry_bind(reg, id, &wl_output_interface,
                                               version < 4 ? version : 4);
        outs[n_outs].wl = o;
        outs[n_outs].scale = 1;
        outs[n_outs].name[0] = '\0';
        wl_output_add_listener(o, &output_listener, NULL);
        n_outs++;
    }
}

static void
registry_global_remove(void *d, struct wl_registry *r, uint32_t id)
{ (void)d;(void)r;(void)id; }

static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */
/*  Control socket                                                     */
/* ------------------------------------------------------------------ */

static const char *
rt_dir(void)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    return rt ? rt : "/tmp";
}

static char *
sock_path(void)
{
    static char p[256];
    if (want_output[0])
        snprintf(p, sizeof(p), "%s/dimctl-%s.sock", rt_dir(), want_output);
    else
        snprintf(p, sizeof(p), "%s/dimctl.sock", rt_dir());
    return p;
}

static char *
pid_path(void)
{
    static char p[256];
    if (want_output[0])
        snprintf(p, sizeof(p), "%s/dimctl-%s.pid", rt_dir(), want_output);
    else
        snprintf(p, sizeof(p), "%s/dimctl.pid", rt_dir());
    return p;
}

static long
pid_of(void)
{
    FILE *f = fopen(pid_path(), "r");
    if (!f) return -1;
    long pid = -1;
    if (fscanf(f, "%ld", &pid) != 1) pid = -1;
    fclose(f);
    return pid;
}

static int
send_cmd(const char *cmd, char *reply, size_t rsz)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock_path());

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { close(fd); return -1; }

    FILE *f = fdopen(fd, "r+");
    if (!f) { close(fd); return -1; }
    fprintf(f, "%s\n", cmd);
    fflush(f);
    if (reply && rsz && fgets(reply, (int)rsz, f))
        reply[strcspn(reply, "\r\n")] = '\0';
    fclose(f);
    return 0;
}

/* Tear the surfaces down but keep the process, socket and Wayland connection:
 * a later "level" then re-shows instantly instead of paying a fresh spawn. */
static void
hide_all(void)
{
    for (int i = 0; i < n_ovl; i++) {
        destroy_overlay(&ovl[i]);
        memset(&ovl[i], 0, sizeof(ovl[i]));
    }
    n_ovl = 0;
    hidden = 1;
}

/* Re-create whatever surfaces were hidden (used when a level arrives while
 * parked). */
static void
ensure_overlays(void)
{
    hidden = 0;
    for (int i = 0; i < n_outs; i++) {
        if (want_output[0] && strcmp(outs[i].name, want_output)) continue;
        create_overlay(&outs[i]);
    }
}

static void
handle_client(int cfd)
{
    FILE *f = fdopen(cfd, "r+");
    if (!f) { close(cfd); return; }

    char line[128];
    int  answered = 0;
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!strncmp(line, "level ", 6)) {
            double v = atof(line + 6);
            if (v < 0.001) v = 0.001;
            if (v > 1.0)   v = 1.0;
            level = v;
            /* Arriving while parked?  Put the surfaces back first. */
            if (hidden || n_ovl == 0)
                ensure_overlays();
            for (int i = 0; i < n_ovl; i++) paint(&ovl[i], level);
            fprintf(f, "ok %.4f\n", level);
        } else if (!strcmp(line, "hide")) {
            hide_all();
            fprintf(f, "ok hidden\n");
        } else if (!strcmp(line, "off")) {
            for (int i = 0; i < n_ovl; i++) destroy_overlay(&ovl[i]);
            n_ovl = 0;
            running = 0;
            fprintf(f, "ok off\n");
        } else if (!strcmp(line, "status")) {
            /* overscan is reported because it comes from the environment the
             * daemon happened to inherit when it was spawned, and a daemon
             * lives a long time: a stray DIMCTL_OVERSCAN from some old test
             * session keeps taking effect after that session is gone. */
            fprintf(f, "level %.4f overlays %d%s overscan %d\n", level, n_ovl,
                    hidden ? " (parked)" : "", overscan());
        } else {
            fprintf(f, "err unknown\n");
        }
        answered = 1;
    }
    if (answered) fflush(f);
    fclose(f);
}

static void
on_term(int s) { (void)s; running = 0; }

/* ------------------------------------------------------------------ */

static int
run_daemon(void)
{
    disp = wl_display_connect(NULL);
    if (!disp) { fprintf(stderr, "dimctl: no Wayland display\n"); return 1; }

    struct wl_registry *reg = wl_display_get_registry(disp);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(disp);
    wl_display_roundtrip(disp);

    if (!layer_shell || !shm || !compositor) {
        fprintf(stderr, "dimctl: compositor lacks layer-shell/shm\n");
        return 1;
    }

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock_path());
    unlink(sa.sun_path);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        perror("bind");
        return 1;
    }
    listen(lfd, 4);

    FILE *pf = fopen(pid_path(), "w");
    if (pf) { fprintf(pf, "%ld\n", (long)getpid()); fclose(pf); }

    signal(SIGTERM, on_term);
    signal(SIGINT,  on_term);

    /* A CLI client that doesn't read our reply closes early; writing to it
     * must not take the daemon down. */
    signal(SIGPIPE, SIG_IGN);

    int pending_flush = 0;

    while (running) {
        while (wl_display_prepare_read(disp) != 0)
            wl_display_dispatch_pending(disp);

        /* prepare_read does NOT flush queued requests; without this the
         * surface commit below never reaches the compositor. */
        if (wl_display_flush(disp) < 0 && errno == EAGAIN)
            pending_flush = 1;

        struct pollfd pfd[2] = {
            { wl_display_get_fd(disp), POLLIN, 0 },
            { lfd,                     POLLIN, 0 },
        };

        int rc = poll(pfd, 2, pending_flush ? 50 : 2000);
        if (rc < 0) {
            wl_display_cancel_read(disp);
            if (errno == EINTR) continue;
            break;
        }
        if (rc > 0 && (pfd[0].revents & POLLIN)) wl_display_read_events(disp);
        else                                      wl_display_cancel_read(disp);

        wl_display_dispatch_pending(disp);
        pending_flush = 0;

        if (rc > 0 && (pfd[1].revents & POLLIN)) {
            int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) handle_client(c);
        }
    }

    for (int i = 0; i < n_ovl; i++) destroy_overlay(&ovl[i]);
    close(lfd);
    unlink(sock_path());
    unlink(pid_path());
    wl_display_disconnect(disp);
    return 0;
}

static void
usage(const char *a)
{
    fprintf(stderr,
      "usage: %s <percent|off|status> [-o OUTPUT]\n"
      "  percent 0.1-100 relative brightness; fractional is fine (37.5)\n", a);
    exit(2);
}

int
main(int argc, char **argv)
{
    const char *what = NULL;
    int daemon_mode = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc)
            snprintf(want_output, sizeof(want_output), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--daemon")) daemon_mode = 1;
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) usage(argv[0]);
        else if (!what) what = argv[i];
        else usage(argv[0]);
    }

    if (daemon_mode) return run_daemon();
    if (!what) usage(argv[0]);

    if (!strcmp(what, "off")) {
        char r[64];
        if (send_cmd("off", r, sizeof(r)) == 0) { printf("dimctl: overlay off\n"); return 0; }
        long p = pid_of();
        if (p > 0 && kill((pid_t)p, 0) == 0) kill((pid_t)p, SIGTERM);
        printf("dimctl: nothing was running\n");
        return 0;
    }

    if (!strcmp(what, "status")) {
        char r[64] = "";
        if (send_cmd("status", r, sizeof(r)) == 0) { printf("dimctl: %s\n", r); return 0; }
        printf("dimctl: daemon not running\n");
        return 1;
    }

    if (!strcmp(what, "park")) {
        char r[64];
        if (send_cmd("hide", r, sizeof(r)) == 0) { printf("dimctl: parked (daemon still up)\n"); return 0; }
        printf("dimctl: nothing to park\n");
        return 0;
    }

    char *end = NULL;
    double pct = strtod(what, &end);
    if (end == what) usage(argv[0]);
    if (pct < 0.1)   pct = 0.1;
    if (pct > 100.0) pct = 100.0;

    char cmd[64];
    snprintf(cmd, sizeof(cmd), "level %.6f", pct / 100.0);

    if (send_cmd(cmd, NULL, 0) != 0) {
        pid_t p = fork();
        if (p == 0) {
            setsid();
            int d = open("/dev/null", O_RDWR);
            if (d >= 0) { dup2(d, 0); dup2(d, 1); dup2(d, 2); }

            /* exec the *resolved* binary path, not /proc/self/exe: comm (what
             * pgrep/pkill -x match) is taken from the executed path's last
             * component, so execing "/proc/self/exe" leaves the daemon looking
             * like a process called "exe" and invisible to `pkill -x dimctl`. */
            char exe[4096];
            ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
            if (n > 0) {
                exe[n] = '\0';
                execl(exe, "dimctl", "--daemon",
                      want_output[0] ? "-o" : NULL,
                      want_output[0] ? want_output : NULL, (char *)NULL);
            } else {
                execl("/proc/self/exe", "dimctl", "--daemon",
                      want_output[0] ? "-o" : NULL,
                      want_output[0] ? want_output : NULL, (char *)NULL);
            }
            _exit(127);
        }
        for (int i = 0; i < 100; i++) {
            usleep(50000);
            if (send_cmd(cmd, NULL, 0) == 0) break;
        }
    }
    printf("dimctl: %.2f%%\n", pct);
    return 0;
}
