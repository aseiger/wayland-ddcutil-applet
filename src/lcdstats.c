/*
 * lcdstats.c - Client for the lcdstats display daemon
 *
 * Maintains a persistent Unix domain socket connection to
 * /tmp/lcdstats.sock using a newline-delimited JSON (JSON Lines) protocol.
 *
 * Client -> server messages:
 *
 *   {"type": "brightness",     "value": 75}\n   # main display brightness 0-100
 *   {"type": "lcd_brightness", "value": 75}\n   # SPI LCD backlight 0-100
 *   {"type": "volume",         "value": 50}\n   # system volume 0-100
 *   {"type": "view",           "value": 0}\n    # switch to screen view N
 *   {"type": "get_status"}\n                     # request current state
 *
 * Server -> client (on connect and in response to get_status):
 *
 *   {"type": "status", "brightness": 75.0, "lcd_brightness": 75.0,
 *    "volume": 50.0, "view": 0}\n
 *
 * A background connection-manager thread keeps the link alive:
 *   - retries every 5s while the daemon is unavailable
 *   - reconnects after 2s if the link drops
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

#define LCDSTATS_SOCK_PATH "/tmp/lcdstats.sock"

/* Retry timing (milliseconds) */
#define LCDSTATS_RETRY_UNAVAILABLE_MS 5000  /* daemon not running yet */
#define LCDSTATS_RETRY_DISCONNECT_MS  2000  /* connection dropped      */
#define LCDSTATS_POLL_MS              250   /* link-alive poll interval */

/* ------------------------------------------------------------------ */
/*  State                                                              */
/* ------------------------------------------------------------------ */

static int sock_fd = -1;
static pthread_mutex_t sock_mutex = PTHREAD_MUTEX_INITIALIZER;

static lcdstats_status_t status = { -1, -1, -1, -1 };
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
 * Read a single newline-terminated line from the socket (non-blocking).
 * Returns 0 on success, -1 if no data or error.
 * Buffer must be at least buf_size bytes.
 */
static int recv_line(char *buf, size_t buf_size)
{
    size_t offset = 0;

    pthread_mutex_lock(&sock_mutex);
    while (offset < buf_size - 1) {
        char c;
        ssize_t n = (sock_fd >= 0) ? recv(sock_fd, &c, 1, MSG_DONTWAIT) : -1;

        if (n <= 0)
            break; /* No more data or error */

        buf[offset++] = c;

        if (c == '\n')
            break; /* Complete line */
    }
    pthread_mutex_unlock(&sock_mutex);

    if (offset > 0 && buf[offset - 1] == '\n')
        return 0;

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
    s.brightness     = json_get_int(line, "brightness", -1);
    s.lcd_brightness = json_get_int(line, "lcd_brightness", -1);
    s.volume         = json_get_int(line, "volume", -1);
    s.view           = json_get_int(line, "view", -1);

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
    char buf[512];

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

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, LCDSTATS_SOCK_PATH, sizeof(addr.sun_path) - 1);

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
    status = (lcdstats_status_t){ -1, -1, -1, -1 };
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

int lcdstats_get_status_request(void)
{
    if (ensure_connected() < 0)
        return -1;

    if (send_no_value("get_status") != 0)
        return -1;

    /* Read the response (the server sends exactly one status line).
     * Retry briefly in case the response has not arrived yet. */
    char buf[512];
    for (int i = 0; i < 20; i++) {
        if (recv_line(buf, sizeof(buf)) == 0) {
            parse_status(buf);
            return 0;
        }
        usleep(10000); /* 10 ms */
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
