/*
 * lcdstats.h - Client for the lcdstats display daemon
 *
 * Maintains a persistent Unix domain socket connection to
 * /tmp/lcdstats.sock (JSON Lines protocol).  A background thread keeps the
 * link alive:
 *
 *   - if the daemon is not running yet, it retries every 5 seconds
 *   - if the connection drops, it reconnects after 2 seconds
 *
 * On every (re)connect the server sends a status JSON, which is parsed and
 * exposed via lcdstats_get_status().  The last-sent brightness, LCD
 * brightness and volume values are also re-sent on connect so the daemon's
 * state stays in sync.
 *
 * Protocol (client -> server):
 *   {"type": "brightness",     "value": 75}   # main display brightness 0-100
 *   {"type": "lcd_brightness", "value": 75}   # SPI LCD backlight 0-100
 *   {"type": "volume",         "value": 50}   # system volume 0-100
 *   {"type": "view",           "value": 0}    # switch to screen view N
 *   {"type": "sdr",            "action": "tune", "delta_hz": 25000}
 *                                             # step SDR center frequency (Hz, +/-)
 *   {"type": "sdr",            "action": "freq", "hz": 910525000}
 *                                             # set SDR center frequency absolutely
 *   {"type": "sdr",            "action": "bandwidth",
 *    "rate_sps": 3000000}                      # set sample rate / bandwidth (S/s;
 *                                             # device may clamp — effective value
 *                                             # comes back in status)
 *   {"type": "sdr",            "action": "gain", "delta_db": -1}
 *                                             # step SDR manual gain (dB, +/-)
 *   {"type": "sdr",            "action": "agc", "on": true}
 *                                             # enable/disable automatic gain
 *   {"type": "get_status"}                     # request current state
 *
 * Server -> client (on connect and in response to get_status):
 *   {"type": "status", "brightness": 75.0, "lcd_brightness": 75.0,
 *    "volume": 50.0, "view": 0,
 *    "views": ["Dashboard", "Fluid", "Repeater", "SDR"],
 *    "sdr": {"center_hz": 910525000, "gain_db": 25.0,
 *            "rate_sps": 2000000, "agc": false}}
 *
 * The `views` field is the daemon's screen registry (the source of truth
 * for available screens and their names): a JSON array of name strings in
 * view-index order.  Clients should not hardcode their own list.
 *
 * The optional `sdr` object carries the SDR waterfall's tuning state
 * (center frequency Hz + manual gain dB); it is null until the daemon has
 * reported it (older daemons omit the field entirely).
 */

#ifndef LCDSTATS_H
#define LCDSTATS_H

/* Upper bound on the number of registered screens we will store. */
#define LCDSTATS_MAX_VIEWS      8

/* Per-name buffer size, including the NUL terminator. */
#define LCDSTATS_VIEW_NAME_LEN 32

/* Forward declaration for callback user_data */
typedef void *gpointer;

/*
 * Snapshot of the daemon's state, as reported by the last status message.
 * Any field that is -1 means "the daemon has never set a value for it".
 */
typedef struct {
    int brightness;      /* main display brightness, 0-100 or -1 */
    int lcd_brightness;  /* SPI LCD backlight, 0-100 or -1       */
    int volume;          /* system volume, 0-100 or -1           */
    int view;            /* active view index, >= 0 or -1        */
    int view_count;      /* number of registered screens (>= 0),
                             -1 until a status with "views" is seen */
    char view_names[LCDSTATS_MAX_VIEWS][LCDSTATS_VIEW_NAME_LEN];
                          /* screen names, position == view index;
                             empty string if not provided          */
    int has_sdr;         /* 1 if the last status carried an "sdr" state object */
    double sdr_center_hz;/* SDR center frequency (Hz), valid if has_sdr */
    float  sdr_gain_db;  /* SDR manual gain (dB),      valid if has_sdr */
    long   sdr_rate_sps; /* SDR sample rate / bandwidth (S/s), valid if has_sdr */
    int    sdr_agc;      /* SDR AGC enabled (0/1),     valid if has_sdr */
} lcdstats_status_t;

/*
 * Callback invoked when the connection state changes.
 * connected: 1 if the socket is currently up, 0 if it is down.
 * user_data:  opaque pointer set by lcdstats_set_connect_callback().
 * May be called from the internal connection thread — marshal to the GTK
 * main loop before touching any widgets.
 */
typedef void (*lcdstats_connect_cb_t)(int connected, gpointer user_data);

/*
 * Start the connection manager.  Safe to call multiple times; it is a no-op
 * if already running.  Returns 0 on success, -1 on failure.
 */
int lcdstats_init(void);

/*
 * Stop the connection manager and close the socket (called on shutdown).
 */
void lcdstats_close(void);

/*
 * Send a main-display brightness update (0-100).
 * Reconnects automatically if the link is down.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_brightness(int value);

/*
 * Send an SPI LCD backlight update (0-100).
 * Reconnects automatically if the link is down.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_lcd_brightness(int value);

/*
 * Send a volume update (0-100).
 * Reconnects automatically if the link is down.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_volume(int value);

/*
 * Send a view switch request.
 * Reconnects automatically if the link is down.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_view(int value);

/*
 * Step the SDR waterfall's center frequency by delta_hz (signed; positive
 * tunes up).  The daemon applies it live while the SDR view is active and
 * remembers it for the next dongle open otherwise.
 * Reconnects automatically if the link is down.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_sdr_tune(long delta_hz);

/*
 * Step the SDR waterfall's manual gain by delta_db (signed; positive raises
 * it).  Same semantics as lcdstats_send_sdr_tune().
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_sdr_gain(double delta_db);

/*
 * Set the SDR waterfall's center frequency absolutely (Hz).
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_sdr_set_freq(long hz);

/*
 * Set the SDR waterfall's sample rate / bandwidth (samples per second; the
 * visible span is +/-rate/2 around center).  The daemon clamps it to the
 * dongle's range — the effective value comes back in status.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_sdr_set_bandwidth(long rate_sps);

/*
 * Enable (on=1) or disable (on=0) automatic gain control.  While AGC is on,
 * the manual gain controls are ignored by the tuner.
 * Returns 0 on success, -1 on error.
 */
int lcdstats_send_sdr_agc(int on);

/*
 * Request the daemon's current state.  The response is parsed and becomes
 * available via lcdstats_get_status().  Returns 0 on success, -1 on error.
 */
int lcdstats_get_status_request(void);

/*
 * Return the most recent status snapshot.  Fields are -1 until the first
 * status message has been received.
 */
lcdstats_status_t lcdstats_get_status(void);

/*
 * Return the current view index (from the last status response), or -1.
 */
int lcdstats_get_view(void);

/*
 * Register a callback invoked whenever the connection state changes.
 * Pass NULL to clear.
 */
void lcdstats_set_connect_callback(lcdstats_connect_cb_t cb, gpointer user_data);

#endif /* LCDSTATS_H */
