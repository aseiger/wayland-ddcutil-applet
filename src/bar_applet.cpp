/*
 * bar_applet - wf-panel-pi plugin for Raspberry Pi OS
 *
 * Provides brightness, LCD brightness, volume and view controls in the
 * Wayland taskbar, keeping an external lcdstats display daemon in sync.
 *
 * Copyright (c) 2026 - MIT License
 */

#include <gtk/gtk.h>
#include <cairo.h>

#include <gtkmm/hvbox.h>

#include <widget.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

extern "C" {
#include <lxutils.h>
}

extern "C" {
#include "brightness.h"
#include "volume.h"
#include "ddc.h"
#include "lcdstats.h"
}

/* Steady-clock milliseconds, for local-activity timestamps. */
static long long now_ms()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/* ------------------------------------------------------------------ */
/*  Plugin class                                                      */
/* ------------------------------------------------------------------ */

class BarAppletWidget : public WayfireWidget
{
    GtkWidget     *panel_button = nullptr;   /* raw C GtkButton      */
    GtkWidget     *panel_icon   = nullptr;   /* raw C GtkImage       */
    GtkWidget     *popup_window = nullptr;
    GtkWidget     *brightness_scale = nullptr;
    GtkWidget     *lcd_scale = nullptr;      /* SPI LCD backlight    */
    GtkWidget     *volume_scale = nullptr;
    GtkWidget     *view_button = nullptr;    /* single view-cycle    */
    GtkWidget     *conn_dot = nullptr;       /* connection indicator */
    GtkWidget     *conn_label = nullptr;     /* connection status text */

    int            last_brightness = -1;
    int            last_lcd_brightness = -1;
    int            last_volume = -1;
    int            current_view = -1;        /* -1 = unknown        */

    /* Fallback cycle length for daemons that do not advertise a screen
     * registry in their status messages.  Current daemons send "views" in
     * every status — that list is the source of truth and is used instead. */
    static constexpr int LEGACY_VIEW_COUNT = 2;
    int            connected = 0;            /* 1 if socket is up    */

    std::thread             poll_thread;
    std::atomic<bool>       poll_stop{false};
    std::atomic<bool>       refresh_pending{false};  /* popup wants a fresh read now */

    /* Slider write jobs, drained by poll_loop off the GTK thread (ddcutil
     * calls take ~200-400 ms and must not block the UI).  -1 == none. */
    std::atomic<int>       job_brightness{-1};
    std::atomic<int>       job_volume{-1};
    std::atomic<int>       job_lcd{-1};
    std::atomic<bool>      job_queued{false};

    /* Last local slider activity per channel (steady-clock ms).  External-
     * change mirroring is suppressed shortly after, so a write still in
     * flight cannot yank a live drag backwards. */
    static constexpr long long MIRROR_SUPPRESS_MS = 1500;
    std::atomic<long long> last_local_brightness{0};
    std::atomic<long long> last_local_volume{0};

    /* Set while we move sliders programmatically (mirrors, cache restore),
     * so value-changed doesn't queue redundant jobs for it. */
    bool                   programmatic_slider_update = false;

    std::mutex              poll_mutex;       /* guards poll_cv wait     */
    std::condition_variable poll_cv;
    std::mutex              io_mutex;         /* serializes DDC/CI access */

    static constexpr int POLL_INTERVAL_MS = 1000;

    /* -------------------------------------------------------------- */
    /*  Build the popup window (plain GtkWindow, not a popover)       */
    /* -------------------------------------------------------------- */

    void build_popup()
    {
        /* Destroy any previous popup — the framework's close_popup()
         * invalidates the layer-shell state, so we must rebuild. */
        if (popup_window)
        {
            gtk_widget_destroy(popup_window);
            popup_window = nullptr;
        }

        popup_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_decorated(GTK_WINDOW(popup_window), FALSE);
        gtk_window_set_skip_taskbar_hint(GTK_WINDOW(popup_window), TRUE);
        gtk_window_set_skip_pager_hint(GTK_WINDOW(popup_window), TRUE);
        gtk_container_set_border_width(GTK_CONTAINER(popup_window), 8);

        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_container_add(GTK_CONTAINER(popup_window), vbox);

        /* --- Brightness (main display) ---------------------------- */
        GtkWidget *br_label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(br_label), "<b>Brightness</b>");
        gtk_widget_set_halign(br_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(vbox), br_label, FALSE, FALSE, 4);

        int br_max = brightness_get_max();
        brightness_scale = gtk_scale_new_with_range(
            GTK_ORIENTATION_HORIZONTAL, 0, br_max > 0 ? br_max : 100, 1);
        gtk_scale_set_draw_value(GTK_SCALE(brightness_scale), TRUE);
        gtk_scale_set_value_pos(GTK_SCALE(brightness_scale), GTK_POS_RIGHT);
        gtk_widget_set_size_request(brightness_scale, 220, -1);
        g_signal_connect(brightness_scale, "value-changed",
                         G_CALLBACK(on_slider_value_changed_cb), this);
        g_signal_connect(brightness_scale, "button-press-event",
                         G_CALLBACK(on_slider_button_press_cb), this);
        g_signal_connect(brightness_scale, "button-release-event",
                         G_CALLBACK(on_slider_released_cb), this);
        gtk_widget_set_tooltip_text(brightness_scale,
            "Drag to set — double-click: 100%, Shift+double-click: 0%");
        gtk_box_pack_start(GTK_BOX(vbox), brightness_scale, FALSE, FALSE, 0);

        /* --- Separator -------------------------------------------- */
        GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_box_pack_start(GTK_BOX(vbox), sep, FALSE, FALSE, 6);

        /* --- LCD Brightness (SPI display) ------------------------- */
        GtkWidget *lcd_label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(lcd_label), "<b>LCD Brightness</b>");
        gtk_widget_set_halign(lcd_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(vbox), lcd_label, FALSE, FALSE, 4);

        lcd_scale = gtk_scale_new_with_range(
            GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
        gtk_scale_set_draw_value(GTK_SCALE(lcd_scale), TRUE);
        gtk_scale_set_value_pos(GTK_SCALE(lcd_scale), GTK_POS_RIGHT);
        gtk_widget_set_size_request(lcd_scale, 220, -1);
        g_signal_connect(lcd_scale, "value-changed",
                         G_CALLBACK(on_slider_value_changed_cb), this);
        g_signal_connect(lcd_scale, "button-press-event",
                         G_CALLBACK(on_slider_button_press_cb), this);
        g_signal_connect(lcd_scale, "button-release-event",
                         G_CALLBACK(on_slider_released_cb), this);
        gtk_widget_set_tooltip_text(lcd_scale,
            "Drag to set — double-click: 100%, Shift+double-click: 0%");
        gtk_box_pack_start(GTK_BOX(vbox), lcd_scale, FALSE, FALSE, 0);

        /* --- Separator -------------------------------------------- */
        GtkWidget *sep2 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_box_pack_start(GTK_BOX(vbox), sep2, FALSE, FALSE, 6);

        /* --- Volume ----------------------------------------------- */
        GtkWidget *vol_label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(vol_label), "<b>Volume</b>");
        gtk_widget_set_halign(vol_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(vbox), vol_label, FALSE, FALSE, 4);

        volume_scale = gtk_scale_new_with_range(
            GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
        gtk_scale_set_draw_value(GTK_SCALE(volume_scale), TRUE);
        gtk_scale_set_value_pos(GTK_SCALE(volume_scale), GTK_POS_RIGHT);
        gtk_widget_set_size_request(volume_scale, 220, -1);
        g_signal_connect(volume_scale, "value-changed",
                         G_CALLBACK(on_slider_value_changed_cb), this);
        g_signal_connect(volume_scale, "button-press-event",
                         G_CALLBACK(on_slider_button_press_cb), this);
        g_signal_connect(volume_scale, "button-release-event",
                         G_CALLBACK(on_slider_released_cb), this);
        gtk_widget_set_tooltip_text(volume_scale,
            "Drag to set — double-click: 100%, Shift+double-click: 0%");
        gtk_box_pack_start(GTK_BOX(vbox), volume_scale, FALSE, FALSE, 0);

        /* --- Separator -------------------------------------------- */
        GtkWidget *sep3 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_box_pack_start(GTK_BOX(vbox), sep3, FALSE, FALSE, 6);

        /* --- View Cycle (single button) --------------------------- */
        GtkWidget *view_title = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(view_title), "<b>View</b>");
        gtk_widget_set_halign(view_title, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(vbox), view_title, FALSE, FALSE, 4);

        view_button = gtk_button_new_with_label("Dashboard");
        gtk_widget_set_hexpand(view_button, TRUE);
        gtk_widget_set_tooltip_text(view_button,
            "Click to cycle to the next view");
        g_signal_connect(view_button, "clicked",
                         G_CALLBACK(on_view_cycle_clicked_cb), this);
        gtk_box_pack_start(GTK_BOX(vbox), view_button, FALSE, FALSE, 0);

        /* --- Connection indicator --------------------------------- */
        GtkWidget *conn_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        conn_dot = gtk_drawing_area_new();
        gtk_widget_set_size_request(conn_dot, 12, 12);
        g_signal_connect(conn_dot, "draw",
                         G_CALLBACK(on_conn_dot_draw_cb), this);

        conn_label = gtk_label_new("Disconnected");
        gtk_widget_set_halign(conn_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(conn_hbox), conn_dot, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(conn_hbox), conn_label, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(vbox), conn_hbox, FALSE, FALSE, 2);

        gtk_widget_show_all(popup_window);
        gtk_widget_hide(popup_window);
    }

    /* -------------------------------------------------------------- */
    /*  Callbacks (static C-style for g_signal_connect)               */
    /* -------------------------------------------------------------- */

    /* -------------------------------------------------------------- */
    /*  Slider handling                                                */
    /*  Sliders apply live: every change queues a write that poll_loop */
    /*  drains off the GTK thread, so it doesn't matter where or how   */
    /*  the drag ends — even if you release outside this window.       */
    /* -------------------------------------------------------------- */

    int slider_which(GtkWidget *s) const
    {
        return (gpointer)s == (gpointer)brightness_scale ? 0 :
               (gpointer)s == (gpointer)volume_scale     ? 1 : 2;
    }

    /* Queue the slider's current value for off-thread application.  Rapid
     * changes coalesce — the worker always writes the latest value. */
    void queue_slider_value(GtkWidget *s, double val)
    {
        int v = (int)(val + 0.5);
        int which = slider_which(s);

        if (which == 0)      job_brightness.store(v);
        else if (which == 1) job_volume.store(v);
        else                 job_lcd.store(v);

        if (which != 2) {
            long long now = now_ms();
            if (which == 0) last_local_brightness.store(now);
            else            last_local_volume.store(now);
        }

        bool was = job_queued.exchange(true);
        if (!was)
            poll_cv.notify_all();
    }

    /* Move a slider without queueing a write (cache restore, mirrors). */
    void set_slider_value(GtkWidget *s, double v)
    {
        programmatic_slider_update = true;
        gtk_range_set_value(GTK_RANGE(s), v);
        programmatic_slider_update = false;
    }

    static gboolean on_slider_value_changed_cb(GtkRange *range, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        if (self->programmatic_slider_update)
            return FALSE;

        self->queue_slider_value(GTK_WIDGET(range), gtk_range_get_value(range));
        return FALSE;
    }

    /* Double-click a slider to jump it straight to an extreme: plain = max,
     * Shift+double-click = 0.  Makes exact min/max easy without fighting the
     * edge of this (small) window. */
    static gboolean on_slider_button_press_cb(GtkWidget *w, GdkEventButton *event,
                                               gpointer)
    {
        if (event->type != GDK_2BUTTON_PRESS)
            return FALSE;   /* ordinary press: let the default jump happen */

        double target = (event->state & GDK_SHIFT_MASK)
                           ? 0.0
                           : gtk_adjustment_get_upper(gtk_range_get_adjustment(GTK_RANGE(w)));
        gtk_range_set_value(GTK_RANGE(w), target);  /* fires value-changed → queued */
        return TRUE;   /* suppress the default jump-to-click-position */
    }

    /* Release is a safety-net flush: value-changed already queued every step
     * of the drag, and on Wayland the release can land outside this window —
     * but queue whatever we currently show anyway. */
    static gboolean on_slider_released_cb(GtkWidget *w, GdkEventButton *, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        self->queue_slider_value(w, gtk_range_get_value(GTK_RANGE(w)));
        return FALSE;
    }

    /* Number of screens the daemon currently registers, or the legacy
     * fallback until a status with a "views" registry has been received. */
    int known_view_count() const
    {
        lcdstats_status_t st = lcdstats_get_status();
        return (st.view_count >= 1) ? st.view_count : LEGACY_VIEW_COUNT;
    }

    /* Update the view-cycle button label to reflect the current view.
     * The screen name comes from the daemon's registry — the server is the
     * source of truth for screens and their names; fall back to "View N"
     * until a registry has been received. */
    void update_view_button_label()
    {
        if (!view_button)
            return;

        int view = current_view;
        if (view < 0)
            view = 0;

        lcdstats_status_t st = lcdstats_get_status();
        const char *name = (st.view_count > view && st.view_names[view][0] != '\0')
                               ? st.view_names[view]
                               : nullptr;
        if (!name) {
            static char dynamic_label[32];
            snprintf(dynamic_label, sizeof(dynamic_label), "View %d", view);
            name = dynamic_label;
        }
        gtk_button_set_label(GTK_BUTTON(view_button), name);
    }

    /*
     * Single view-cycle button: each click advances to the next view,
     * wrapping around.  The screen list (count + names) is owned by the
     * display server and re-fetched after every click, so newly added
     * screens show up without restarting the applet.
     */
    static void on_view_cycle_clicked_cb(GtkButton *, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);

        lcdstats_status_t st = lcdstats_get_status();
        int view = (st.view >= 0) ? st.view : self->current_view;
        if (view < 0)
            view = 0;

        int next = (view + 1) % self->known_view_count();
        if (lcdstats_send_view(next) != 0)
            return;

        /* The server is the source of truth for available screens and their
         * names — refresh the list after each cycle click, which also
         * confirms which view the daemon actually switched to. */
        lcdstats_get_status_request();
        st = lcdstats_get_status();
        self->current_view = (st.view >= 0) ? st.view : next;
        self->update_view_button_label();
    }

    /*
     * Draw the connection-status dot (green = connected, red = not).
     */
    static gboolean on_conn_dot_draw_cb(GtkWidget *, cairo_t *cr,
                                         gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        double r = 5.0;
        cairo_arc(cr, r, r, r, 0, 2 * G_PI);
        if (self->connected) {
            cairo_set_source_rgb(cr, 0.20, 0.78, 0.35);
        } else {
            cairo_set_source_rgb(cr, 0.85, 0.25, 0.25);
        }
        cairo_fill(cr);
        return FALSE;
    }

    /*
     * Connection-state change callback.  Invoked from the lcdstats
     * connection thread, so marshal the UI update onto the GTK main loop.
     */
    struct ConnUpdate
    {
        BarAppletWidget *self;
        int              connected;
    };

    static gboolean apply_conn_update_cb(gpointer data)
    {
        auto *c = static_cast<ConnUpdate *>(data);
        auto *self = c->self;
        self->connected = c->connected;

        if (self->conn_label)
            gtk_label_set_text(GTK_LABEL(self->conn_label),
                               c->connected ? "Connected" : "Disconnected");
        if (self->conn_dot)
            gtk_widget_queue_draw(self->conn_dot);

        /* Refresh slider values from the daemon's reported state. */
        lcdstats_status_t st = lcdstats_get_status();
        if (st.brightness >= 0 && self->brightness_scale)
            self->set_slider_value(self->brightness_scale, st.brightness);
        if (st.lcd_brightness >= 0 && self->lcd_scale)
            self->set_slider_value(self->lcd_scale, st.lcd_brightness);
        else if (self->last_lcd_brightness >= 0 && self->lcd_scale)
            self->set_slider_value(self->lcd_scale, self->last_lcd_brightness);
        if (st.volume >= 0 && self->volume_scale)
            self->set_slider_value(self->volume_scale, st.volume);
        if (st.view >= 0) {
            self->current_view = st.view;
            self->update_view_button_label();
        }

        delete c;
        return G_SOURCE_REMOVE;
    }

    static void lcdstats_connect_cb(int connected, gpointer user_data)
    {
        auto *self = static_cast<BarAppletWidget *>(user_data);
        auto *c = new ConnUpdate{self, connected};
        g_idle_add(apply_conn_update_cb, c);
    }

    /* Result of one polling cycle, applied on the GTK main thread */
    struct PollResult
    {
        BarAppletWidget *self;
        int              brightness;   /* -1 == unchanged */
        int              volume;       /* -1 == unchanged */
        bool             refresh_popup;/* true: a fresh daemon status was also
                                          fetched — sync LCD slider + view label */
        bool             local = false;/* true: local job completed — bookkeeping only */
        int              lcd   = -1;   /* last locally applied LCD value, or -1 */
    };

    /* Apply mirrored changes on the main loop (UI + lcdstats) */
    static gboolean apply_poll_result_cb(gpointer data)
    {
        auto *r = static_cast<PollResult *>(data);
        auto *self = r->self;

        /* Local job completions only need bookkeeping — the poll worker has
         * already applied these values to hardware/daemon. */
        if (r->local) {
            if (r->brightness >= 0) self->last_brightness = r->brightness;
            if (r->volume >= 0)     self->last_volume = r->volume;
            if (r->lcd >= 0)        self->last_lcd_brightness = r->lcd;
            delete r;
            return G_SOURCE_REMOVE;
        }

        if (r->brightness >= 0)
        {
            self->last_brightness = r->brightness;
            lcdstats_send_brightness(r->brightness);
            if (self->popup_window && gtk_widget_get_visible(self->popup_window) && self->brightness_scale)
                self->set_slider_value(self->brightness_scale, r->brightness);
        }

        if (r->volume >= 0)
        {
            self->last_volume = r->volume;
            lcdstats_send_volume(r->volume);
            if (self->popup_window && gtk_widget_get_visible(self->popup_window) && self->volume_scale)
                self->set_slider_value(self->volume_scale, r->volume);
        }

        /* A popup-triggered refresh also carries a fresh daemon status —
         * slide the LCD slider and view label to it (the DDC values above
         * already corrected brightness/volume). */
        if (r->refresh_popup && self->popup_window &&
            gtk_widget_get_visible(self->popup_window))
        {
            lcdstats_status_t st = lcdstats_get_status();
            if (st.lcd_brightness >= 0)
            {
                if (self->lcd_scale)
                    self->set_slider_value(self->lcd_scale, st.lcd_brightness);
                self->last_lcd_brightness = st.lcd_brightness;
            }
            else if (self->last_lcd_brightness >= 0 && self->lcd_scale)
                self->set_slider_value(self->lcd_scale,
                                       self->last_lcd_brightness);

            if (st.view >= 0)
            {
                self->current_view = st.view;
                self->update_view_button_label();
            }
        }

        delete r;
        return G_SOURCE_REMOVE;
    }

    /* Background poll loop: slow DDC/CI reads off the main thread */
    void poll_loop()
    {
        while (!poll_stop)
        {
            /* True when a popup just opened and wants an immediate hardware
             * + status refresh (skips the interval wait at the bottom). */
            bool refresh = refresh_pending.exchange(false);

            /* --- Queued slider writes (off the GTK thread; ddcutil is slow) --- */
            job_queued.store(false);   /* consume flag first: new changes re-queue + notify */
            int jb = job_brightness.exchange(-1);
            int jv = job_volume.exchange(-1);
            int jl = job_lcd.exchange(-1);

            if (jb >= 0 || jv >= 0) {
                std::lock_guard<std::mutex> lk(io_mutex);
                if (jb >= 0) brightness_set(jb);
                if (jv >= 0) volume_set(jv);
            }
            if (jl >= 0)
                lcdstats_send_lcd_brightness(jl);

            if (jb >= 0 || jv >= 0 || jl >= 0) {
                /* Sync the daemon's copy of the hardware values too. */
                if (jb >= 0) lcdstats_send_brightness(jb);
                if (jv >= 0) lcdstats_send_volume(jv);

                auto *r = new PollResult{this, jb, jv, false, true, jl};
                g_idle_add(apply_poll_result_cb, r);   /* bookkeeping only */
            }

            int br, vol;
            {
                std::lock_guard<std::mutex> lk(io_mutex);
                br  = brightness_get();
                vol = volume_get();
            }

            /* Fresh daemon status for the just-opened popup.  This blocks up
             * to ~400 ms, but we are off the GTK main thread now. */
            if (refresh)
                lcdstats_get_status_request();

            long long now = now_ms();
            int br_changed  = -1, vol_changed = -1;
            if (br >= 0 && br != last_brightness &&
                now - last_local_brightness.load() > MIRROR_SUPPRESS_MS)
                br_changed = br;
            if (vol >= 0 && vol != last_volume &&
                now - last_local_volume.load() > MIRROR_SUPPRESS_MS)
                vol_changed = vol;

            if (br_changed >= 0 || vol_changed >= 0 || refresh)
            {
                auto *r = new PollResult{this, br_changed, vol_changed, refresh};
                g_idle_add(apply_poll_result_cb, r);
            }

            std::unique_lock<std::mutex> lk(poll_mutex);
            poll_cv.wait_for(lk, std::chrono::milliseconds(POLL_INTERVAL_MS),
                             [this] { return poll_stop.load() ||
                                             job_queued.load() ||
                                             refresh_pending.load(); });
        }
    }

    /* Click handler for the panel button */
    static void on_button_clicked(GtkButton *, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        self->show_popup();
    }

    /* Show the popup at the panel button (framework handles dismiss) */
    void show_popup()
    {
        build_popup();

        /* Main-display brightness & volume: start from the last known
         * hardware values (kept fresh by the background poll).  A fresh
         * DDC/CI read is requested off the GTK thread at the end of this
         * function and applied in place when it lands, so the popup can
         * appear instantly instead of waiting on ddcutil. */
        if (last_brightness >= 0)
            set_slider_value(brightness_scale, last_brightness);
        if (last_volume >= 0)
            set_slider_value(volume_scale, last_volume);

        /* Refresh LCD brightness from the daemon's reported state
         * (socket-only — there is no local hardware source).  The status
         * cache is updated by the background refresh requested below. */
        lcdstats_status_t st = lcdstats_get_status();
        if (st.lcd_brightness >= 0)
        {
            set_slider_value(lcd_scale, st.lcd_brightness);
            last_lcd_brightness = st.lcd_brightness;
        }
        else if (last_lcd_brightness >= 0)
        {
            /* Server has no value yet — fall back to our last sent value. */
            set_slider_value(lcd_scale, last_lcd_brightness);
        }

        /* Sync view from the server (parsed on connect) if we haven't yet */
        if (current_view < 0)
            current_view = st.view;
        update_view_button_label();

        /* Reflect the current connection state in the indicator. */
        if (conn_label)
            gtk_label_set_text(GTK_LABEL(conn_label),
                               connected ? "Connected" : "Disconnected");
        if (conn_dot)
            gtk_widget_queue_draw(conn_dot);

        /* Use the wf-panel-pi framework popup helper — this handles
         * positioning, layer-shell, and auto-dismiss on click-outside. */
        popup_window_at_button(popup_window, panel_button);

        /* Now wake the poll thread for an immediate hardware + daemon status
         * refresh; results are applied to the (now visible) sliders in place.
         * Nothing here blocks: the DDC reads and status request run off the
         * GTK main thread. */
        refresh_pending = true;
        poll_cv.notify_all();
    }

  public:
    void init(Gtk::HBox *container) override
    {
        /* Use raw C GTK widgets — this matches the stock plugin pattern
         * and ensures find_panel() can locate the panel window correctly
         * for popup positioning. */
        panel_icon = gtk_image_new_from_icon_name(
            "preferences-desktop-display", GTK_ICON_SIZE_BUTTON);

        panel_button = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(panel_button), GTK_RELIEF_NONE);
        gtk_container_add(GTK_CONTAINER(panel_button), panel_icon);
        gtk_widget_set_tooltip_text(panel_button,
                                    "Display Settings – Brightness & Volume");

        g_signal_connect(panel_button, "clicked",
                         G_CALLBACK(on_button_clicked), this);

        /* Pack the raw C button into the gtkmm HBox via its C handle */
        gtk_box_pack_start(GTK_BOX(container->gobj()),
                           panel_button, FALSE, FALSE, 0);
        gtk_widget_show_all(panel_button);

        /* Connect to lcdstats daemon — current brightness, LCD brightness
         * & volume are sent automatically on connect (and on any reconnect). */
        lcdstats_init();

        /* Register a callback so the UI (view button, sliders, connection
         * indicator) stays in sync when the connection state changes or the
         * daemon reports new state. */
        lcdstats_set_connect_callback(lcdstats_connect_cb, this);

        /* Prefer the in-process libddcutil backend for DDC/CI reads/writes;
         * if it can't open a display, brightness.c / volume.c transparently
         * fall back to spawning the `ddcutil` CLI.  The one-time I2C probe
         * happens here rather than on the first slider read. */
        ddc_backend_init();

        last_brightness = brightness_get();
        last_volume = volume_get();
        last_lcd_brightness = -1;

        /* Poll at ~1Hz on a worker thread so the slow DDC/CI reads never
         * block the GTK main loop. External changes are mirrored to
         * lcdstats and the popup sliders without hammering the I2C bus. */
        poll_thread = std::thread(&BarAppletWidget::poll_loop, this);
    }

    ~BarAppletWidget() override
    {
        poll_stop = true;
        poll_cv.notify_all();
        if (poll_thread.joinable())
            poll_thread.join();
        lcdstats_close();
        if (popup_window)
            gtk_widget_destroy(popup_window);
    }
};

/* ------------------------------------------------------------------ */
/*  Plugin entry points (extern "C")                                  */
/* ------------------------------------------------------------------ */

extern "C" {

WayfireWidget *create()
{
    return new BarAppletWidget();
}

void destroy(WayfireWidget *w)
{
    delete w;
}

const char *display_name()
{
    return "Display Settings";
}

const char *package_name()
{
    return "bar_applet";
}

const conf_table_t *config_params()
{
    /* No user-configurable params yet */
    static const conf_table_t params[] = {
        {CONF_NONE, NULL, NULL}
    };
    return params;
}

} /* extern "C" */
