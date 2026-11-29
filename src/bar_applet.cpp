/*
 * bar_applet - wf-panel-pi plugin for Raspberry Pi OS
 *
 * Provides brightness, LCD brightness, volume, view and SDR tuning controls
 * in the Wayland taskbar, keeping an external lcdstats display daemon in
 * sync.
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
#include <strings.h>  /* strcasecmp (POSIX, case-insensitive view-name match) */
#include <thread>

extern "C" {
#include <lxutils.h>
}

extern "C" {
#include "brightness.h"
#include "volume.h"
#include "ddc.h"
#include "lcdstats.h"
#include "dimap.h"
#include "dimctl_client.h"
}

/* Steady-clock milliseconds, for local-activity timestamps. */
static long long now_ms()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/* SDR tuning steps used by the applet's tuning buttons (visible only while
 * the daemon is showing its SDR waterfall view).  The waterfall spans ±1 MHz
 * around center at its 2 MS/s sample rate: the fine step is a classic
 * narrowband spacing, the coarse step moves a quarter of the visible band. */
static constexpr long   FREQ_STEP_FINE_HZ   = 25L * 1000L;
static constexpr long   FREQ_STEP_COARSE_HZ = 250L * 1000L;
static constexpr double GAIN_STEP_DB        = 1.0;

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
    GtkWidget     *link_check = nullptr;     /* tie LCD to main bar  */
    GtkWidget     *volume_scale = nullptr;
    GtkWidget     *view_button = nullptr;    /* single view-cycle    */
    GtkWidget     *sdr_sep = nullptr;        /* separator above SDR section  */
    GtkWidget     *sdr_box = nullptr;        /* whole tuning section         */
    GtkWidget     *freq_label = nullptr;     /* center freq + gain readout   */
    GtkWidget     *freq_entry = nullptr;     /* absolute center freq input (MHz) */
    GtkWidget     *bw_entry   = nullptr;     /* bandwidth input (MHz == S/s)   */
    GtkWidget     *agc_check  = nullptr;     /* AGC on/off toggle              */
    GtkWidget     *gain_btn_minus = nullptr; /* dimmed while AGC is on         */
    GtkWidget     *gain_btn_plus  = nullptr;

    /* True only while WE drive the AGC checkbox from a status update, so its
     * "toggled" signal doesn't echo back into another daemon write. */
    bool                   suppressing_agc_toggle = false;
    GtkWidget     *conn_dot = nullptr;       /* connection indicator */
    GtkWidget     *conn_label = nullptr;     /* connection status text */

    int            last_brightness = -1;
    int            last_lcd_brightness = -1;
    int            last_volume = -1;
    int            current_view = -1;        /* -1 = unknown        */

    /* Extended main-display brightness.  `cur_pos` is the slider position
     * (0..DIM_POS_MAX, fractional) and is the applet's source of truth; it
     * splits into a DDC backlight value plus a compositor overlay level via
     * dimap.h, which is why the panel's 101 DDC values no longer cap either
     * the floor or the resolution.  `applied_ddc` is what we last wrote,
     * used to tell our own writes apart from external changes. */
    double         cur_pos = -1.0;
    double         cur_overlay = 1.0;
    int            applied_ddc = -1;

    /* Fallback cycle length for daemons that do not advertise a screen
     * registry in their status messages.  Current daemons send "views" in
     * every status — that list is the source of truth and is used instead. */
    static constexpr int LEGACY_VIEW_COUNT = 2;
    int            connected = 0;            /* 1 if socket is up    */

    std::thread             poll_thread;
    std::atomic<bool>       poll_stop{false};
    std::atomic<bool>       refresh_pending{false};  /* popup wants a fresh read now */

    /* Slider write jobs, drained by poll_loop off the GTK thread (ddcutil
     * calls take ~200-400 ms and must not block the UI).  -1 == none.
     * job_brightness carries the extended position scaled by 100, so a
     * fractional slider position survives the hand-off to the worker. */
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

    /* Linked brightness: moving either bar moves the other to the same
     * fraction of its own range (see dim_lcd_for_pos).  Suppressed while the
     * checkbox itself is being set from the saved preference. */
    bool                   link = false;
    bool                   suppress_link_toggle = false;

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

        /* Extended range: dim_pos_min()..100 with fractional steps, log-uniform
         * in light output.  Above the "panel min" mark this is the panel's own
         * DDC backlight; below it the backlight sits at its floor and the
         * compositor overlay takes over, which is what gets us darker than the
         * hardware minimum -- and 0.25 steps instead of 1.  The bottom of the
         * bar is deliberately not black: see BAR_APPLET_DIM_POS_MIN. */
        brightness_scale = gtk_scale_new_with_range(
            GTK_ORIENTATION_HORIZONTAL, dim_pos_min(), DIM_POS_MAX, 0.25);
        gtk_scale_set_draw_value(GTK_SCALE(brightness_scale), TRUE);
        gtk_scale_set_value_pos(GTK_SCALE(brightness_scale), GTK_POS_RIGHT);
        gtk_widget_set_size_request(brightness_scale, 220, -1);
        gtk_scale_add_mark(GTK_SCALE(brightness_scale),
                           dim_pos_for_lum(dim_backlight_floor()),
                           GTK_POS_BOTTOM, (char *)"panel min");
        g_signal_connect(brightness_scale, "value-changed",
                         G_CALLBACK(on_slider_value_changed_cb), this);
        g_signal_connect(brightness_scale, "button-press-event",
                         G_CALLBACK(on_slider_button_press_cb), this);
        g_signal_connect(brightness_scale, "button-release-event",
                         G_CALLBACK(on_slider_released_cb), this);
        gtk_widget_set_tooltip_text(brightness_scale,
            "Drag to set — double-click: 100%, Shift+double-click: darkest\n"
            "Above the mark: panel backlight (DDC).  Below it: the panel is at\n"
            "its minimum and a compositor overlay dims further.");
        gtk_box_pack_start(GTK_BOX(vbox), brightness_scale, FALSE, FALSE, 0);

        /* --- Separator -------------------------------------------- */
        GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_box_pack_start(GTK_BOX(vbox), sep, FALSE, FALSE, 6);

        /* --- LCD Brightness (SPI display) ------------------------- */
        GtkWidget *lcd_label = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(lcd_label), "<b>LCD Brightness</b>");
        gtk_widget_set_halign(lcd_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(vbox), lcd_label, FALSE, FALSE, 4);

        /* SPI LCD backlight duty cycle.  Floor of 1, not 0: at duty 0 the
         * panel goes fully black and looks dead until someone finds the
         * slider again. */
        lcd_scale = gtk_scale_new_with_range(
            GTK_ORIENTATION_HORIZONTAL, 1, 100, 1);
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
            "Drag to set — double-click: 100%, Shift+double-click: minimum (1)");
        gtk_box_pack_start(GTK_BOX(vbox), lcd_scale, FALSE, FALSE, 0);

        /* --- Link the two bars ------------------------------------- */
        link_check = gtk_check_button_new_with_label(
            "Link LCD to main brightness");
        gtk_widget_set_halign(link_check, GTK_ALIGN_START);
        suppress_link_toggle = true;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(link_check), link);
        suppress_link_toggle = false;
        g_signal_connect(link_check, "toggled",
                         G_CALLBACK(on_link_toggled_cb), this);
        gtk_widget_set_tooltip_text(link_check,
            "Moving either bar moves the other to the same fraction of its\n"
            "own range.  Uncheck to set the SPI LCD independently.");
        gtk_box_pack_start(GTK_BOX(vbox), link_check, FALSE, FALSE, 0);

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

        /* --- SDR Tuning (visible only while the active view is SDR) */
        sdr_sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_box_pack_start(GTK_BOX(vbox), sdr_sep, FALSE, FALSE, 6);

        sdr_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);

        GtkWidget *sdr_title = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(sdr_title), "<b>SDR Tuning</b>");
        gtk_widget_set_halign(sdr_title, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(sdr_box), sdr_title, FALSE, FALSE, 2);

        /* Center frequency + gain as reported by the daemon. */
        freq_label = gtk_label_new("tuning…");
        gtk_widget_set_halign(freq_label, GTK_ALIGN_START);
        gtk_box_pack_start(GTK_BOX(sdr_box), freq_label, FALSE, FALSE, 0);

        auto add_freq_button = [this](GtkWidget *row, const char *label,
                                      long delta_hz)
        {
            /* The step is a compile-time constant that fits in a pointer-sized
             * int — no heap allocation needed for per-button data. */
            GtkWidget *b = gtk_button_new_with_label(label);
            gtk_widget_set_hexpand(b, TRUE);
            g_object_set_data(G_OBJECT(b), "tune-delta",
                              GINT_TO_POINTER((int)delta_hz));
            g_signal_connect(b, "clicked",
                             G_CALLBACK(on_sdr_tune_clicked_cb), this);
            gtk_box_pack_start(GTK_BOX(row), b, TRUE, TRUE, 0);
        };

        GtkWidget *row_fine = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        add_freq_button(row_fine, "- 25 kHz", -FREQ_STEP_FINE_HZ);
        add_freq_button(row_fine, "+ 25 kHz", +FREQ_STEP_FINE_HZ);

        GtkWidget *row_coarse = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        add_freq_button(row_coarse, "- 250 kHz", -FREQ_STEP_COARSE_HZ);
        add_freq_button(row_coarse, "+ 250 kHz", +FREQ_STEP_COARSE_HZ);

        /* --- Absolute center frequency input (MHz, Enter to apply) ------ */
        GtkWidget *freq_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        {
            GtkWidget *flabel = gtk_label_new("Freq");
            freq_entry = gtk_entry_new();
            gtk_entry_set_width_chars(GTK_ENTRY(freq_entry), 10);
            gtk_widget_set_hexpand(freq_entry, TRUE);
            gtk_widget_set_tooltip_text(freq_entry,
                "Center frequency in MHz — press Enter to apply");
            g_signal_connect(freq_entry, "activate",
                             G_CALLBACK(on_sdr_freq_entered_cb), this);
            GtkWidget *fsuffix = gtk_label_new("MHz");
            gtk_box_pack_start(GTK_BOX(freq_row), flabel, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(freq_row), freq_entry, TRUE, TRUE, 0);
            gtk_box_pack_start(GTK_BOX(freq_row), fsuffix, FALSE, FALSE, 0);
        }

        /* --- Bandwidth input (kHz == sample rate; span is ±half) --------- */
        GtkWidget *bw_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        {
            GtkWidget *blabel = gtk_label_new("BW");
            bw_entry = gtk_entry_new();
            gtk_entry_set_width_chars(GTK_ENTRY(bw_entry), 10);
            gtk_widget_set_hexpand(bw_entry, TRUE);
            gtk_widget_set_tooltip_text(bw_entry,
                "Bandwidth in kHz (= sample rate; span is ±half around center) — press Enter to apply");
            g_signal_connect(bw_entry, "activate",
                             G_CALLBACK(on_sdr_bw_entered_cb), this);
            GtkWidget *bsuffix = gtk_label_new("kHz");
            gtk_box_pack_start(GTK_BOX(bw_row), blabel, FALSE, FALSE, 0);
            gtk_box_pack_start(GTK_BOX(bw_row), bw_entry, TRUE, TRUE, 0);
            gtk_box_pack_start(GTK_BOX(bw_row), bsuffix, FALSE, FALSE, 0);
        }

        /* --- AGC toggle -------------------------------------------------- */
        agc_check = gtk_check_button_new_with_label("AGC");
        gtk_widget_set_halign(agc_check, GTK_ALIGN_START);
        gtk_widget_set_tooltip_text(agc_check,
            "Automatic gain control — overrides the manual gain while on");
        g_signal_connect(agc_check, "toggled",
                         G_CALLBACK(on_sdr_agc_toggled_cb), this);

        /* --- Manual gain (ignored by the tuner while AGC is on) ---------- */
        GtkWidget *row_gain = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        auto make_gain_button = [this](const char *label,
                                      int delta_db) -> GtkWidget *
        {
            GtkWidget *b = gtk_button_new_with_label(label);
            gtk_widget_set_hexpand(b, TRUE);
            g_object_set_data(G_OBJECT(b), "gain-delta",
                              GINT_TO_POINTER(delta_db));
            g_signal_connect(b, "clicked",
                             G_CALLBACK(on_sdr_gain_clicked_cb), this);
            return b;
        };
        gain_btn_minus = make_gain_button("- gain", -(int)GAIN_STEP_DB);
        gain_btn_plus  = make_gain_button("+ gain", +(int)GAIN_STEP_DB);

        gtk_box_pack_start(GTK_BOX(row_gain), gain_btn_minus, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(row_gain), gain_btn_plus, TRUE, TRUE, 0);

        gtk_box_pack_start(GTK_BOX(sdr_box), row_fine, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(sdr_box), row_coarse, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(sdr_box), freq_row, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(sdr_box), bw_row, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(sdr_box), agc_check, FALSE, FALSE, 2);
        gtk_box_pack_start(GTK_BOX(sdr_box), row_gain, FALSE, FALSE, 0);

        gtk_box_pack_start(GTK_BOX(vbox), sdr_box, FALSE, FALSE, 0);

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
        update_sdr_section();   /* hides the tuning section unless SDR is active */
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
        int which = slider_which(s);

        /* Brightness carries a fractional position; scale by 100 so the
         * worker thread gets it intact through an atomic int. */
        if (which == 0)      job_brightness.store((int)(val * 100.0 + 0.5));
        else if (which == 1) job_volume.store((int)(val + 0.5));
        else                 job_lcd.store((int)(val + 0.5));

        if (which != 2) {
            long long now = now_ms();
            if (which == 0) last_local_brightness.store(now);
            else            last_local_volume.store(now);
        }

        /* Linked: the other bar follows, to the same fraction of its own
         * range.  set_slider_value() is echo-safe, so this cannot loop. */
        if (link && which == 0 && lcd_scale) {
            int duty = (int)(dim_lcd_for_pos(val) + 0.5);
            set_slider_value(lcd_scale, duty);
            job_lcd.store(duty);
            last_lcd_brightness = duty;
        } else if (link && which == 2 && brightness_scale) {
            int pos_x100 = (int)(dim_pos_for_lcd(val) * 100.0 + 0.5);
            set_slider_value(brightness_scale, pos_x100 / 100.0);
            job_brightness.store(pos_x100);
            /* This is us moving the backlight, not someone else — stamp it so
             * the poll loop does not mirror it straight back. */
            last_local_brightness.store(now_ms());
        }

        wake_poll_worker();
    }

    /* Hand a queued job to the worker (it coalesces; latest value wins). */
    void wake_poll_worker(void)
    {
        bool was = job_queued.exchange(true);
        if (!was)
            poll_cv.notify_all();
    }

    /* Turning the link on ties them immediately: the LCD snaps to where the
     * main bar says it belongs.  Turning it off leaves both where they are. */
    static void on_link_toggled_cb(GtkToggleButton *btn, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        if (self->suppress_link_toggle)
            return;

        self->link = gtk_toggle_button_get_active(btn);
        self->save_link_pref();

        if (self->link && self->brightness_scale && self->lcd_scale) {
            int duty = (int)(dim_lcd_for_pos(
                                gtk_range_get_value(GTK_RANGE(self->brightness_scale)))
                            + 0.5);
            self->set_slider_value(self->lcd_scale, duty);
            self->job_lcd.store(duty);
            self->last_lcd_brightness = duty;
            self->wake_poll_worker();
        }
    }

    /* --- link preference (small file next to the saved slider position) --- */
    static const char *link_pref_path(void)
    {
        static char p[512];
        if (!p[0])
            snprintf(p, sizeof(p), "%s/link", dim_state_dir());
        return p;
    }

    static int load_link_pref(void)
    {
        FILE *f = fopen(link_pref_path(), "r");
        if (!f)
            return 0;
        int v = 0;
        if (fscanf(f, "%d", &v) != 1)
            v = 0;
        fclose(f);
        return v ? 1 : 0;
    }

    void save_link_pref(void) const
    {
        FILE *f = fopen(link_pref_path(), "w");
        if (!f)
            return;
        fprintf(f, "%d\n", link ? 1 : 0);
        fclose(f);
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

    /* The slider's own lower bound wins: plain double-click = max,
     * Shift+double-click = that slider's minimum (the brightness bar bottoms
     * out at dim_pos_min(), the LCD at duty 1).  Makes exact min/max easy
     * without fighting the edge of this (small) window. */
    static gboolean on_slider_button_press_cb(GtkWidget *w, GdkEventButton *event,
                                               gpointer)
    {
        if (event->type != GDK_2BUTTON_PRESS)
            return FALSE;   /* ordinary press: let the default jump happen */

        double target = (event->state & GDK_SHIFT_MASK)
                           ? gtk_adjustment_get_lower(gtk_range_get_adjustment(GTK_RANGE(w)))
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
        self->update_sdr_section();   /* entering/leaving SDR shows/hides tuning */
    }

    /* -------------------------------------------------------------- */
    /*  SDR tuning — shown only while the daemon's active view is the */
    /*  waterfall, identified by its REGISTERED NAME (not index), so  */
    /*  reordering or inserting views never breaks the check.         */
    /* -------------------------------------------------------------- */

    /* True while the daemon's active view is the SDR waterfall.
     * Daemons that do not advertise a screen registry can never match,
     * in which case the tuning section stays hidden. */
    bool is_sdr_view_active(const lcdstats_status_t &st) const
    {
        if (st.view < 0 || st.view_count <= 0 || st.view >= st.view_count)
            return false;
        const char *name = st.view_names[st.view];
        return name[0] != '\0' && strcasecmp(name, "SDR") == 0;
    }

    /* Show/hide the tuning section and refresh its center-freq/gain readout.
     * Call from the GTK main thread only (popup build/refresh paths). */
    void update_sdr_section()
    {
        if (!sdr_box)
            return;

        lcdstats_status_t st = lcdstats_get_status();
        bool show = is_sdr_view_active(st);
        gtk_widget_set_visible(sdr_sep, show);
        gtk_widget_set_visible(sdr_box, show);

        char text[64];
        if (show && st.has_sdr && st.sdr_center_hz > 0) {
            if (st.sdr_agc != 0)
                snprintf(text, sizeof(text), "%g MHz · AGC",
                         st.sdr_center_hz / 1e6);
            else
                snprintf(text, sizeof(text), "%g MHz · %g dB",
                         st.sdr_center_hz / 1e6, (double)st.sdr_gain_db);
        } else {
            snprintf(text, sizeof(text), "tuning…");
        }
        if (freq_label)
            gtk_label_set_text(GTK_LABEL(freq_label), text);

        /* Absolute-value inputs mirror the daemon's reported state.  Only
         * refreshed from status-update paths (popup open / after our own
         * commits), so they don't clobber a half-typed value mid-edit. */
        if (freq_entry && st.has_sdr && st.sdr_center_hz > 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%g", st.sdr_center_hz / 1e6);
            gtk_entry_set_text(GTK_ENTRY(freq_entry), buf);
        }
        if (bw_entry && st.has_sdr && st.sdr_rate_sps > 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%g", st.sdr_rate_sps / 1000.0);
            gtk_entry_set_text(GTK_ENTRY(bw_entry), buf);
        }

        /* AGC checkbox follows the daemon; manual-gain buttons are dimmed
         * while it is on (the tuner ignores them then). */
        if (agc_check) {
            suppressing_agc_toggle = true;
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(agc_check),
                                         st.has_sdr && st.sdr_agc != 0);
            suppressing_agc_toggle = false;
        }
        bool gain_usable = !(st.has_sdr && st.sdr_agc != 0);
        if (gain_btn_minus)
            gtk_widget_set_sensitive(gain_btn_minus, gain_usable);
        if (gain_btn_plus)
            gtk_widget_set_sensitive(gain_btn_plus, gain_usable);
    }

    /* Frequency step buttons: the signed delta travels in widget data. */
    static void on_sdr_tune_clicked_cb(GtkButton *btn, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        long delta_hz = (long)(int)GPOINTER_TO_INT(
                g_object_get_data(G_OBJECT(btn), "tune-delta"));

        if (lcdstats_send_sdr_tune(delta_hz) != 0)
            return;   /* link down — nothing to tune */

        /* The daemon re-tunes the waterfall and reports back the new center —
         * refresh so the readout catches up (same pattern as view cycling). */
        lcdstats_get_status_request();
        self->update_sdr_section();
    }

    /* Gain step buttons: signed integer dB steps in widget data. */
    static void on_sdr_gain_clicked_cb(GtkButton *btn, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        double delta_db = (double)(int)GPOINTER_TO_INT(
                g_object_get_data(G_OBJECT(btn), "gain-delta"));

        if (lcdstats_send_sdr_gain(delta_db) != 0)
            return;

        lcdstats_get_status_request();
        self->update_sdr_section();
    }

    /* Center-frequency entry: committed on Enter. */
    static void on_sdr_freq_entered_cb(GtkEntry *entry, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        const char *text = gtk_entry_get_text(entry);
        double mhertz = g_ascii_strtod(text, nullptr);
        if (!(mhertz > 0.0))
            return;   /* invalid input — leave the field as-is */

        long hz = (long)(mhertz * 1e6 + 0.5);
        if (lcdstats_send_sdr_set_freq(hz) != 0)
            return;

        lcdstats_get_status_request();   /* readout reflects the clamped value */
        self->update_sdr_section();
    }

    /* Bandwidth entry: committed on Enter.  kHz of span == kS/s, so this is a
     * direct sample-rate request; the daemon reports back what stuck. */
    static void on_sdr_bw_entered_cb(GtkEntry *entry, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        const char *text = gtk_entry_get_text(entry);
        double khz = g_ascii_strtod(text, nullptr);
        if (!(khz > 0.0))
            return;

        long rate_sps = (long)(khz * 1000.0 + 0.5);
        if (lcdstats_send_sdr_set_bandwidth(rate_sps) != 0)
            return;

        lcdstats_get_status_request();   /* effective rate may be clamped */
        self->update_sdr_section();
    }

    /* AGC toggle: on, the tuner ignores manual gain entirely. */
    static void on_sdr_agc_toggled_cb(GtkCheckButton *cb, gpointer data)
    {
        auto *self = static_cast<BarAppletWidget *>(data);
        if (self->suppressing_agc_toggle)
            return;   /* we set this from a status update — don't echo it back */

        /* The active state lives on the GtkToggleButton parent class. */
        int on = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(cb)) ? 1 : 0;
        if (lcdstats_send_sdr_agc(on) != 0)
            return;   /* the next status refresh re-syncs the box either way */

        lcdstats_get_status_request();
        self->update_sdr_section();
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

        /* Refresh slider values from the daemon's reported state.  The
         * brightness slider is NOT taken from the daemon: it carries a
         * rounded 0-100 value and would snap away the fractional position
         * this applet owns.  Only adopt it when we have no local state yet. */
        lcdstats_status_t st = lcdstats_get_status();
        if (st.brightness >= 0 && self->brightness_scale && self->cur_pos < 0.0)
        {
            self->cur_pos = dim_pos_for_ddc_overlay((int)st.brightness, 1.0);
            self->set_slider_value(self->brightness_scale, self->cur_pos);
        }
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
        self->update_sdr_section();   /* tuning section follows the active view */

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
        int              brightness;   /* slider position x100, -1 == unchanged */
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
            /* Mirrored external change: position x100 from the poll worker. */
            double p = r->brightness / 100.0;
            self->cur_pos = p;
            if (self->popup_window && gtk_widget_get_visible(self->popup_window) && self->brightness_scale)
                self->set_slider_value(self->brightness_scale, p);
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
            self->update_sdr_section();   /* fresh status may have changed view */
        }

        delete r;
        return G_SOURCE_REMOVE;
    }

    /* Apply one slider position to both dimming mechanisms.  Runs on the
     * poll worker because the DDC/CI write is slow; state bookkeeping is
     * done here too since this thread owns those fields. */
    void apply_extended_pos(double pos)
    {
        int    ddc;
        double overlay;
        dim_split(dim_lum_for_pos(pos), &ddc, &overlay);

        /* Overlay FIRST: it answers in ~1 ms, while the DDC write can sit on a
         * flaky I2C bus for hundreds of ms (longer when libddcutil retries).
         * Writing backlight before touching the overlay is what made the dim
         * region feel dead on entry. */
        dimctl_set_percent(overlay * 100.0);

        {
            std::lock_guard<std::mutex> lk(io_mutex);
            if (ddc != applied_ddc)
                brightness_set(ddc);
        }

        applied_ddc     = ddc;
        cur_overlay     = overlay;
        cur_pos         = pos;
        last_brightness = ddc;

        dim_save_pos(pos);

        /* The daemon's copy stays a plain 0-100 brightness value. */
        lcdstats_send_brightness((int)(pos + 0.5));
    }

    /* Background poll loop: slow DDC/CI reads off the main thread */
    void poll_loop()
    {
        int cycle = 0;

        /* An external backlight change must be reported twice before we act on
         * it: a single stale read (the write is still in flight, or the bus
         * retried) would otherwise yank the slider back out from under a live
         * drag once the suppression window expires. */
        int seen_br = -1;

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
                if (jv >= 0) volume_set(jv);
            }
            /* jb is a slider position x100; it drives DDC + overlay together. */
            if (jb >= 0)
                apply_extended_pos(jb / 100.0);
            if (jl >= 0)
                lcdstats_send_lcd_brightness(jl);

            if (jb >= 0 || jv >= 0 || jl >= 0) {
                /* Sync the daemon's copy of the hardware values too.
                 * (Brightness was already sent by apply_extended_pos.) */
                if (jv >= 0) lcdstats_send_volume(jv);

                auto *r = new PollResult{this, -1, jv, false, true, jl};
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

            /* External backlight change (panel OSD buttons, a stray ddcutil
             * run)?  Compare against what WE wrote, then keep our overlay and
             * re-express the slider so it matches the new hardware state.
             * PollResult.brightness carries that position x100. */
            if (br >= 0 && applied_ddc >= 0 && br != applied_ddc &&
                br == seen_br &&
                now - last_local_brightness.load() > MIRROR_SUPPRESS_MS)
            {
                applied_ddc     = br;
                last_brightness = br;
                double p        = dim_pos_for_ddc_overlay(br, cur_overlay);
                cur_pos         = p;
                dim_save_pos(p);
                lcdstats_send_brightness((int)(p + 0.5));
                br_changed      = (int)(p * 100.0 + 0.5);
            }
            if (vol >= 0 && vol != last_volume &&
                now - last_local_volume.load() > MIRROR_SUPPRESS_MS)
                vol_changed = vol;

            seen_br = br;

            if (br_changed >= 0 || vol_changed >= 0 || refresh)
            {
                auto *r = new PollResult{this, br_changed, vol_changed, refresh};
                g_idle_add(apply_poll_result_cb, r);
            }

            /* Self-heal the overlay: if labwc restarted, its layer surface is
             * gone while we still believe a dim level is applied — the panel
             * would silently sit brighter than the slider says.  Cheap ping a
             * few times a minute, only while we actually need the overlay. */
            if (++cycle % 5 == 0 && cur_overlay < 0.995 && !dimctl_ping()) {
                double p = cur_pos;
                if (p >= 0.0)
                    apply_extended_pos(p);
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
        if (cur_pos >= 0.0)
            set_slider_value(brightness_scale, cur_pos);
        else if (last_brightness >= 0)
            set_slider_value(brightness_scale,
                             dim_pos_for_ddc_overlay(last_brightness, 1.0));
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

        /* Extended brightness: adopt the saved slider position if there is
         * one (so an overlay that vanished with a restarted daemon comes
         * back), otherwise mirror whatever the panel is doing right now. */
        dim_init();

        double saved = -1.0;
        if (dim_load_pos(&saved) == 0) {
            cur_pos     = saved;
            cur_overlay = dim_overlay_for_pos(saved);
            /* applied_ddc stays -1 on purpose: the first drain then writes the
             * backlight unconditionally, so a change made while the panel was
             * down (OSD buttons, another tool) gets corrected. */
            job_brightness.store((int)(saved * 100.0 + 0.5));
        } else {
            last_brightness = brightness_get();
            applied_ddc     = last_brightness;
            cur_pos         = dim_pos_for_ddc_overlay(
                                  last_brightness >= 0 ? last_brightness : 100,
                                  1.0);
        }

        last_volume = volume_get();
        last_lcd_brightness = -1;

        /* Linked-bars preference (off unless the user turned it on). */
        link = load_link_pref() != 0;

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
