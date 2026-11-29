/*
 * lcdstats.c - Client for the lcdstats display daemon
 *
 * Maintains a persistent Unix domain socket connection to the lcdstats
 * daemon using a newline-delimited JSON (JSON Lines) protocol.  The socket
 * path is /tmp/lcdstats.sock by default, overridable via the
 * LCDSTATS_SOCK_PATH environment variable (used by integration tests).
 *
 * Client -> server messages:
 *
 *   {"type": "brightness",     "value": 75}\n   # main display brightness 0-100
 *   {"type": "lcd_brightness", "value": 75}\n   # SPI LCD backlight 0-100
 *   {"type": "volume",         "value": 50}\n   # system volume 0-100
 *   {"type": "view",           "value": 0}\n    # switch to screen view N
 *   {"type": "sdr",            "action": "tune",
 *    "delta_hz": 25000}\n                          # step SDR center frequency (Hz, +/-)
 *   {"type": "sdr",            "action": "freq",
 *    "hz": 910525000}\n                             # set SDR center frequency absolutely
 *   {"type": "sdr",            "action": "bandwidth",
 *    "rate_sps": 3000000}\n                          # set sample rate / bandwidth (S/s)
 *   {"type": "sdr",            "action": "gain",
 *    "delta_db": -1}\n                             # step SDR manual gain (dB, +/-)
 *   {"type": "sdr",            "action": "agc", "on": true}\n
 *                                             # enable/disable automatic gain
 *   {"type": "get_status"}\n                     # request current state
 *
 * Server -> client (on connect and in response to get_status):
 *
 *   {"type": "status", "brightness": 75.0, "lcd_brightness": 75.0,
 *    "volume": 50.0, "view": 0,
 *    "views": ["Dashboard", "Fluid", "Repeater", "SDR"],
 *    "sdr": {"center_hz": 910525000, "gain_db": 25.0}}\n
 *
 * The `views` array is the daemon's screen registry (source of truth for
 * available screens and their names): name strings in view-index order.
 * The optional `sdr` object carries the SDR waterfall tuning state; it is
 * null until the daemon has reported it, and absent on older daemons.
 *
 * A background connection-manager thread keeps the link alive:
 *   - polls the link every 250 ms; a dropped link triggers an immediate
 *     reconnect attempt, then retries every 5s while the daemon stays down
 * On every (re)connect the status JSON is parsed (all four fields) and the
 * last-sent brightness / lcd_brightness / volume values are re-sent so the
 * daemon's state is restored after a restart.
 */

#include "lcdstats.h"
#include "brightness.h"
#include "volume.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#define LCDSTATS_SOCK_PATH_DEFAULT "/tmp/lcdstats.sock"

/*
 * The socket path defaults to /tmp/lcdstats.sock but can be overridden with
 * the LCDSTATS_SOCK_PATH environment variable.  Production runs use the
 * default; integration tests point it at a private socket so they never
 * touch the live daemon's link.
 */
static const char *sock_path(void)
{
    static const char *path = NULL;

    if (!path) {
        path = getenv("LCDSTATS_SOCK_PATH");
        if (!path || !*path)
            path = LCDSTATS_SOCK_PATH_DEFAULT;
    }
    return path;
}

/* Retry timing (milliseconds) */
#define LCDSTATS_RETRY_UNAVAILABLE_MS 5000  /* daemon not running yet */
#define LCDSTATS_POLL_MS              250   /* link-alive poll interval */

/* ------------------------------------------------------------------ */
/*  State                                                              */
/* ------------------------------------------------------------------ */

static int sock_fd = -1;
static pthread_mutex_t sock_mutex = PTHREAD_MUTEX_INITIALIZER;

static lcdstats_status_t status;
static pthread_mutex_t status_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Last values sent to the daemon (re-sent on reconnect to restore state) */
static int last_brightness = -1;
static int last_volume = -1;
static int last_lcd_brightness = -1;

/* Connection manager thread */
static pthread_t       cm_thread;
static pthread_mutex_t cm_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cm_cv    = PTHREAD_COND_INITIALIZER;
static int             cm_running = 0;
static int             cm_stop    = 0;

/* Callbacks */
static lcdstats_connect_cb_t connect_cb = NULL;
static gpointer              connect_cb_user_data = NULL;

/*
 * Compute an absolute deadline `ms` milliseconds from now, for use with
 * pthread_cond_timedwait.  Returns a pointer to a static timespec.
 */
static const struct timespec *cm_deadline(long ms)
{
    static struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec  += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec  += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return &ts;
}

/* ------------------------------------------------------------------ */
/*  Minimal JSON helpers (no external deps)                            */
/* ------------------------------------------------------------------ */

/*
 * Extract an integer value for a given key from a simple JSON object.
 * Handles both integer and float representations.
 * Returns the value on success, or defval if the key is not found.
 */
static int json_get_int(const char *json, const char *key, int defval)
{
    char search[64];
    snprintf(search, sizeof(search), "\"%s\"", key);

    const char *pos = strstr(json, search);
    if (!pos)
        return defval;

    pos += strlen(search);

    /* Skip ':' and whitespace */
    while (*pos == ':' || *pos == ' ' || *pos == '\t')
        pos++;

    /* Parse optional sign, digits, optional decimal part */
    char *end = NULL;
    double d = strtod(pos, &end);
    return (int)d;
}

/*
 * Like json_get_int() but keeps the full double range — needed for values
 * beyond 32-bit integers (e.g. center frequencies in Hz).
 */
static double json_get_double(const char *json, const char *key, double defval)
{
    char search[64];
    snprintf(search, sizeof(search), "\"%s\"", key);

    const char *pos = strstr(json, search);
    if (!pos)
        return defval;

    pos += strlen(search);
    while (*pos == ':' || *pos == ' ' || *pos == '\t')
        pos++;

    char *end = NULL;
    double d = strtod(pos, &end);
    if (end == pos)
        return defval;   /* not a number at all */
    return d;
}

/*
 * Extract a boolean value for a given key ("true" / "false").
 * Returns the value on success, or defval if the key is absent/other.
 */
static int json_get_bool(const char *json, const char *key, int defval)
{
    char search[64];
    snprintf(search, sizeof(search), "\"%s\"", key);

    const char *pos = strstr(json, search);
    if (!pos)
        return defval;

    pos += strlen(search);
    while (*pos == ':' || *pos == ' ' || *pos == '\t')
        pos++;

    if (strncmp(pos, "true", 4) == 0)
        return 1;
    if (strncmp(pos, "false", 5) == 0)
        return 0;
    return defval;
}

/*
 * Parse the "views" screen registry out of a status line into `s`:
 *
 *   ... "views": ["Dashboard", "Fluid", "Repeater"] ...
 *
 * Name position == view index.  Handles backslash-escaped characters in
 * strings; stops at the closing bracket or LCDSTATS_MAX_VIEWS entries.
 * If the field is absent (older daemon), s->view_count stays -1 and all
 * names stay empty.
 */
static void parse_views(const char *line, lcdstats_status_t *s)
{
    const char *v = strstr(line, "\"views\"");

    if (!v)
        return;

    v += strlen("\"views\"");
    while (*v == ':' || *v == ' ' || *v == '\t')
        v++;

    if (*v != '[')
        return;

    s->view_count = 0;
    v++; /* skip '[' */

    for (;;) {
        /* Skip to the next '"' (start of a name) or ']' (end of array). */
        while (*v && *v != '"' && *v != ']')
            v++;

        if (*v == ']')
            break;
        if (!*v)
            break; /* malformed — treat what we have as the list */

        /* Extract one JSON string (with backslash escapes). */
        char name[LCDSTATS_VIEW_NAME_LEN];
        size_t n = 0;
        v++; /* skip opening quote */
        while (*v && *v != '"') {
            char c = *v;
            if (c == '\\' && v[1]) {
                v++;
                switch (*v) {
                    case 'n':  c = '\n'; break;
                    case 't':  c = '\t'; break;
                    case 'r':  c = '\r'; break;
                    case '"':  c = '"';  break;
                    case '/':  c = '/';  break;
                    case '\\': c = '\\'; break;
                    default:   c = *v;  break; /* keep unknown escapes as-is */
                }
            }
            if (n + 1 < sizeof(name))
                name[n++] = c;
            v++;
        }
        name[n] = '\0';

        if (*v == '"')
            v++; /* skip closing quote */

        /* Cap at the storage limit — never report more screens than we have
         * room for (callers index view_names[] by view position). */
        if (s->view_count >= LCDSTATS_MAX_VIEWS)
            break;

        snprintf(s->view_names[s->view_count],
                 LCDSTATS_VIEW_NAME_LEN, "%s", name);
        s->view_count++;
    }
}

/*
 * Parse the optional "sdr" tuning state out of a status line into `s`:
 *
 *   ... "sdr": {"center_hz": 910525000, "gain_db": 25.0} ...
 *
 * Absent or null field (older daemons / not yet reported) leaves has_sdr
 * at 0 — the struct is zeroed before parsing, so nothing else to do.
 */
static void parse_sdr(const char *line, lcdstats_status_t *s)
{
    /* Find the "sdr" JSON KEY — a view merely NAMED "sdr" would appear in
     * the views array first and must not be mistaken for the field. */
    const char *p = NULL;
    for (const char *cand = strstr(line, "\"sdr\""); cand; cand = strstr(cand + 1, "\"sdr\"")) {
        const char *q = cand + strlen("\"sdr\"");
        while (*q == ' ' || *q == '\t')
            q++;
        if (*q == ':') {
            p = q;
            break;
        }
    }
    if (!p)
        return;

    p++;                    /* skip ':' */
    while (*p == ' ' || *p == '\t')
        p++;

    if (*p != '{')          /* null or malformed — no state */
        return;

    s->has_sdr         = 1;
    s->sdr_center_hz   = json_get_double(line, "center_hz", -1.0);
    s->sdr_gain_db     = (float)json_get_double(line, "gain_db", -1.0);
    /* Newer fields default to sensible values on older daemons: full-rate
     * waterfall (2 MS/s is the daemon's own default) and manual gain. */
    s->sdr_rate_sps    = (long)json_get_double(line, "rate_sps", 2000000.0);
    s->sdr_agc         = json_get_bool(line, "agc", 0);
}

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                   */
/* ------------------------------------------------------------------ */

static void drop_connection(void)
{
    if (sock_fd >= 0) {
        close(sock_fd);
        sock_fd = -1;
    }
}

/*
 * Low-level send on the persistent socket.  The caller must hold sock_mutex.
 * Returns 0 on success, -1 on error (caller should drop & retry).
 */
static int raw_send_locked(const char *type, int value)
{
    if (sock_fd < 0)
        return -1;

    char buf[128];
    int len = snprintf(buf, sizeof(buf),
                       "{\"type\": \"%s\", \"value\": %d}\n", type, value);

    /* MSG_NOSIGNAL avoids SIGPIPE if the peer closed */
    ssize_t n = send(sock_fd, buf, (size_t)len, MSG_NOSIGNAL);
    if (n != len)
        return -1;

    return 0;
}

/*
 * Send a value message, holding the socket lock for the duration.
 * Returns 0 on success, -1 on error.
 */
static int send_value(const char *type, int value)
{
    pthread_mutex_lock(&sock_mutex);
    int rc = raw_send_locked(type, value);
    pthread_mutex_unlock(&sock_mutex);
    return rc;
}

/*
 * Send a message with no value (e.g. get_status).
 * Returns 0 on success, -1 on error.
 */
static int send_no_value(const char *type)
{
    char buf[128];
    int len = snprintf(buf, sizeof(buf), "{\"type\": \"%s\"}\n", type);

    pthread_mutex_lock(&sock_mutex);
    ssize_t n = (sock_fd >= 0) ? send(sock_fd, buf, (size_t)len, MSG_NOSIGNAL) : -1;
    pthread_mutex_unlock(&sock_mutex);
    return (n == len) ? 0 : -1;
}

/*
 * Line reader with carry-over buffer.
 *
 * A status line can arrive split across several socket reads, so a partial
 * line is kept in rline_buf until the newline arrives — data must never be
 * consumed-and-lost.  If a line ever exceeds the carry buffer (should not
 * happen: longest possible status << LCDSTATS_LINE_BUF_SIZE), it is dropped
 * up to its newline so the stream stays in sync.
 *
 * All state is guarded by sock_mutex; recv_line() may be called from any
 * thread.  Returns 0 with a NUL-terminated line in buf, or -1 if no complete
 * line is available yet (pending partial data is retained for next call).
 */
#define LCDSTATS_LINE_BUF_SIZE 2048

static char   rline_buf[LCDSTATS_LINE_BUF_SIZE];
static size_t rline_len = 0;
static int    rline_discard = 0; /* current line is oversized — drop to '\n' */
static int    rline_fd = -1;     /* socket generation the carry data belongs to */

static int recv_line(char *buf, size_t buf_size)
{
    pthread_mutex_lock(&sock_mutex);
    if (sock_fd < 0) {
        pthread_mutex_unlock(&sock_mutex);
        return -1;
    }

    /* New socket generation — any carried data is from a dead connection. */
    if (rline_fd != sock_fd) {
        rline_fd = sock_fd;
        rline_len = 0;
        rline_discard = 0;
    }

    for (;;) {
        char c;
        ssize_t n = recv(sock_fd, &c, 1, MSG_DONTWAIT);

        if (n <= 0)
            break; /* no more data pending right now */

        if (c == '\n') {
            int keep = !rline_discard;
            size_t len = rline_len;
            rline_len = 0;
            rline_discard = 0;

            if (keep && len < buf_size - 1) {
                memcpy(buf, rline_buf, len);
                buf[len] = '\0';
                pthread_mutex_unlock(&sock_mutex);
                return 0; /* complete line */
            }
            continue; /* completed but oversized — dropped */
        }

        if (!rline_discard && rline_len + 1 < LCDSTATS_LINE_BUF_SIZE)
            rline_buf[rline_len++] = c;
        else
            rline_discard = 1;
    }

    pthread_mutex_unlock(&sock_mutex);
    return -1;
}

/*
 * Parse a status response from the server.
 * {"type": "status", "brightness": 75.0, "lcd_brightness": 75.0,
 *  "volume": 50.0, "view": 0}
 */
static void parse_status(const char *line)
{
    /* Check if this is a status message */
    if (!strstr(line, "\"type\"") || !strstr(line, "\"status\""))
        return;

    lcdstats_status_t s;
    memset(&s, 0, sizeof(s));
    s.brightness     = json_get_int(line, "brightness", -1);
    s.lcd_brightness = json_get_int(line, "lcd_brightness", -1);
    s.volume         = json_get_int(line, "volume", -1);
    s.view           = json_get_int(line, "view", -1);
    s.view_count     = -1; /* no registry until the views field is parsed */
    parse_views(line, &s);
    parse_sdr(line, &s);

    pthread_mutex_lock(&status_mutex);
    status = s;
    pthread_mutex_unlock(&status_mutex);
}

/*
 * On connect, the server sends a status JSON — read and parse it.
 * The response may not have arrived yet, so retry briefly.
 */
static void read_initial_status(void)
{
    char buf[1024];

    /* Wait for the status line (up to ~200 ms) */
    for (int i = 0; i < 20; i++) {
        if (recv_line(buf, sizeof(buf)) == 0) {
            parse_status(buf);
            break;
        }
        usleep(10000); /* 10 ms */
    }

    /* Drain any remaining data in the buffer (server might send more) */
    while (recv_line(buf, sizeof(buf)) == 0)
        parse_status(buf);
}

/*
 * Send current brightness, LCD brightness and volume (called right after
 * connect, so the daemon's state is restored after a restart).
 */
static void send_current_values(void)
{
    if (last_brightness >= 0)
        send_value("brightness", last_brightness);

    if (last_lcd_brightness >= 0)
        send_value("lcd_brightness", last_lcd_brightness);

    if (last_volume >= 0)
        send_value("volume", last_volume);
}

/*
 * Open the socket and connect.  On success, reads the status the server
 * sends on connect and re-sends our last known values.
 * Returns 0 on success, -1 on failure.
 */
static int do_connect(void)
{
    pthread_mutex_lock(&sock_mutex);
    drop_connection();

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        pthread_mutex_unlock(&sock_mutex);
        return -1;
    }

    const char *path = sock_path();

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        /* Daemon not running — silently ignore */
        close(fd);
        pthread_mutex_unlock(&sock_mutex);
        return -1;
    }

    sock_fd = fd;
    pthread_mutex_unlock(&sock_mutex);

    /*
     * Server sends a status JSON on connect — parse it to learn the current
     * view index and any other state.
     */
    read_initial_status();

    send_current_values();
    return 0;
}

/*
 * Ensure the socket is connected.  Returns 0 if ready, -1 if not.
 */
static int ensure_connected(void)
{
    pthread_mutex_lock(&sock_mutex);
    int ready = (sock_fd >= 0);
    pthread_mutex_unlock(&sock_mutex);

    if (ready)
        return 0;
    return do_connect();
}

/*
 * Send a typed value message, reconnecting once on failure.
 */
static int lcdstats_send(const char *type, int value)
{
    if (ensure_connected() < 0)
        return -1;

    if (send_value(type, value) == 0)
        return 0;

    /* Write failed — connection stale.  Reconnect and retry. */
    if (do_connect() < 0)
        return -1;

    return send_value(type, value);
}

/*
 * Send an arbitrary pre-formatted JSON line (NUL-terminated), reconnecting
 * once on failure — same semantics as lcdstats_send().
 */
static int send_body(const char *body)
{
    size_t len = strlen(body);

    if (ensure_connected() < 0)
        return -1;

    pthread_mutex_lock(&sock_mutex);
    ssize_t n = (sock_fd >= 0) ? send(sock_fd, body, len, MSG_NOSIGNAL) : -1;
    pthread_mutex_unlock(&sock_mutex);
    if (n == (ssize_t)len)
        return 0;

    /* Write failed — connection stale.  Reconnect and retry. */
    if (do_connect() < 0)
        return -1;

    pthread_mutex_lock(&sock_mutex);
    n = (sock_fd >= 0) ? send(sock_fd, body, len, MSG_NOSIGNAL) : -1;
    pthread_mutex_unlock(&sock_mutex);
    return (n == (ssize_t)len) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/*  Connection manager                                                 */
/* ------------------------------------------------------------------ */

/*
 * Notify the registered callback of a connection-state change.
 * Called from the connection-manager thread.
 */
static void notify_connect(int is_connected)
{
    if (connect_cb)
        connect_cb(is_connected, connect_cb_user_data);
}

/*
 * Check whether the socket is still alive by attempting a non-blocking
 * recv.  A closed peer reports ECONNRESET / 0 bytes.
 */
static int socket_alive(void)
{
    char probe;
    ssize_t n = recv(sock_fd, &probe, 1, MSG_DONTWAIT | MSG_PEEK);
    if (n == 0)
        return 0;   /* orderly close by the peer — dead */
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        return 0;   /* error (e.g. ECONNRESET) — dead */
    return 1;
}

/*
 * Connection-manager loop.  Keeps the link up:
 *   - retries every 5s while the daemon is unavailable
 *   - reconnects after 2s if the link drops
 */
static void *cm_loop(void *arg)
{
    (void)arg;

    int was_connected = 0;

    while (!cm_stop) {
        pthread_mutex_lock(&sock_mutex);
        int have_fd = (sock_fd >= 0);
        pthread_mutex_unlock(&sock_mutex);

        if (have_fd) {
            /* Link is up — verify it is still alive. */
            pthread_mutex_lock(&sock_mutex);
            int alive = (sock_fd >= 0) && socket_alive();
            pthread_mutex_unlock(&sock_mutex);

            if (!alive) {
                /* Connection dropped — clean up and fall through to reconnect. */
                pthread_mutex_lock(&sock_mutex);
                drop_connection();
                pthread_mutex_unlock(&sock_mutex);

                if (was_connected) {
                    was_connected = 0;
                    notify_connect(0);
                }
            } else {
                if (!was_connected) {
                    was_connected = 1;
                    notify_connect(1);
                }
                /* Idle while connected. */
                pthread_mutex_lock(&cm_mutex);
                pthread_cond_timedwait(&cm_cv, &cm_mutex, cm_deadline(LCDSTATS_POLL_MS));
                pthread_mutex_unlock(&cm_mutex);
                continue;
            }
        }

        /* Not connected (or just dropped) — try to (re)connect. */
        if (do_connect() == 0) {
            was_connected = 1;
            notify_connect(1);
            /* Idle while connected. */
            pthread_mutex_lock(&cm_mutex);
            pthread_cond_timedwait(&cm_cv, &cm_mutex, cm_deadline(LCDSTATS_POLL_MS));
            pthread_mutex_unlock(&cm_mutex);
            continue;
        }

        /* Connect failed — daemon unavailable.  Retry after the backoff. */
        if (was_connected) {
            was_connected = 0;
            notify_connect(0);
        }
        pthread_mutex_lock(&cm_mutex);
        pthread_cond_timedwait(&cm_cv, &cm_mutex, cm_deadline(LCDSTATS_RETRY_UNAVAILABLE_MS));
        pthread_mutex_unlock(&cm_mutex);
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

int lcdstats_init(void)
{
    pthread_mutex_lock(&cm_mutex);
    if (cm_running) {
        pthread_mutex_unlock(&cm_mutex);
        return 0;
    }
    cm_running = 1;
    cm_stop = 0;
    pthread_mutex_unlock(&cm_mutex);

    if (pthread_create(&cm_thread, NULL, cm_loop, NULL) != 0) {
        pthread_mutex_lock(&cm_mutex);
        cm_running = 0;
        pthread_mutex_unlock(&cm_mutex);
        return -1;
    }
    return 0;
}

void lcdstats_close(void)
{
    pthread_mutex_lock(&cm_mutex);
    if (!cm_running) {
        pthread_mutex_unlock(&cm_mutex);
        return;
    }
    cm_stop = 1;
    pthread_cond_broadcast(&cm_cv);
    pthread_mutex_unlock(&cm_mutex);

    if (pthread_join(cm_thread, NULL) != 0)
        return;

    pthread_mutex_lock(&sock_mutex);
    drop_connection();
    pthread_mutex_unlock(&sock_mutex);

    pthread_mutex_lock(&status_mutex);
    memset(&status, 0, sizeof(status));
    status.brightness     = -1;
    status.lcd_brightness = -1;
    status.volume         = -1;
    status.view           = -1;
    status.view_count     = -1;
    status.has_sdr        = 0;
    status.sdr_center_hz  = -1.0;
    status.sdr_gain_db    = -1.0f;
    status.sdr_rate_sps   = 0;
    status.sdr_agc        = 0;
    pthread_mutex_unlock(&status_mutex);

    last_brightness = last_volume = last_lcd_brightness = -1;

    pthread_mutex_lock(&cm_mutex);
    cm_running = 0;
    pthread_mutex_unlock(&cm_mutex);
}

int lcdstats_send_brightness(int value)
{
    last_brightness = value;
    return lcdstats_send("brightness", value);
}

int lcdstats_send_lcd_brightness(int value)
{
    last_lcd_brightness = value;
    return lcdstats_send("lcd_brightness", value);
}

int lcdstats_send_volume(int value)
{
    last_volume = value;
    return lcdstats_send("volume", value);
}

int lcdstats_send_view(int value)
{
    return lcdstats_send("view", value);
}

int lcdstats_send_sdr_tune(long delta_hz)
{
    char body[96];
    snprintf(body, sizeof(body),
             "{\"type\": \"sdr\", \"action\": \"tune\", \"delta_hz\": %ld}\n",
             delta_hz);
    return send_body(body);
}

int lcdstats_send_sdr_gain(double delta_db)
{
    char body[96];
    snprintf(body, sizeof(body),
             "{\"type\": \"sdr\", \"action\": \"gain\", \"delta_db\": %g}\n",
             delta_db);
    return send_body(body);
}

int lcdstats_send_sdr_set_freq(long hz)
{
    char body[96];
    snprintf(body, sizeof(body),
             "{\"type\": \"sdr\", \"action\": \"freq\", \"hz\": %ld}\n",
             hz);
    return send_body(body);
}

int lcdstats_send_sdr_set_bandwidth(long rate_sps)
{
    char body[96];
    snprintf(body, sizeof(body),
             "{\"type\": \"sdr\", \"action\": \"bandwidth\", \"rate_sps\": %ld}\n",
             rate_sps);
    return send_body(body);
}

int lcdstats_send_sdr_agc(int on)
{
    char body[96];
    snprintf(body, sizeof(body),
             "{\"type\": \"sdr\", \"action\": \"agc\", "
              "\"on\": %s}\n",
             on ? "true" : "false");
    return send_body(body);
}

int lcdstats_get_status_request(void)
{
    if (ensure_connected() < 0)
        return -1;

    if (send_no_value("get_status") != 0)
        return -1;

    /*
     * Wait for the response line, then drain any further lines already
     * pending (e.g. an unsolicited on-connect status that arrived late).
     * Every line is a complete status; parsing them in arrival order means
     * the last one — the freshest — wins in the cache.
     */
    char buf[1024];

    for (int i = 0; i < 40; i++) { /* up to ~400 ms */
        if (recv_line(buf, sizeof(buf)) == 0) {
            parse_status(buf);
            while (recv_line(buf, sizeof(buf)) == 0)
                parse_status(buf); /* drain anything else pending */
            return 0;
        }
        usleep(10000); /* response may not have arrived yet */
    }

    return -1;
}

lcdstats_status_t lcdstats_get_status(void)
{
    pthread_mutex_lock(&status_mutex);
    lcdstats_status_t s = status;
    pthread_mutex_unlock(&status_mutex);
    return s;
}

int lcdstats_get_view(void)
{
    return lcdstats_get_status().view;
}

void lcdstats_set_connect_callback(lcdstats_connect_cb_t cb, gpointer user_data)
{
    connect_cb = cb;
    connect_cb_user_data = user_data;
}
