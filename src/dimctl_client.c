/*
 * dimctl_client.c - unix-socket client for the dimctl overlay daemon.
 */

#include "dimctl_client.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* At or above this the overlay is pointless; remove it so the compositor can
 * scan out the primary plane directly instead of compositing a full-screen
 * blend every frame. */
#define DIMCTL_OFF_AT 99.5

#define IO_TIMEOUT_MS 1200

static const char *
socket_path(void)
{
    /* Sized to sockaddr_un::sun_path so the copy below can never truncate. */
    static char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (path[0])
        return path;

    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt)
        rt = "/tmp";

    snprintf(path, sizeof(path), "%s/dimctl.sock", rt);
    return path;
}

/* Send one command, optionally collecting the first line of the reply.
 * Returns 0 on success (reply buffer untouched if NULL). */
static int
xchg(const char *cmd, char *reply, size_t reply_len)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    struct timeval tv = { IO_TIMEOUT_MS / 1000, (IO_TIMEOUT_MS % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", socket_path());

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }

    ssize_t n = write(fd, cmd, strlen(cmd));
    if (n < 0) { close(fd); return -1; }
    if (write(fd, "\n", 1) < 0) { close(fd); return -1; }

    if (reply && reply_len) {
        size_t got = 0;
        while (got + 1 < reply_len) {
            ssize_t r = read(fd, reply + got, 1);
            if (r <= 0)
                break;
            if (reply[got] == '\n')
                break;
            got++;
        }
        reply[got] = '\0';
    }

    close(fd);
    return 0;
}

/* Bring the daemon up by running the dimctl CLI, which self-daemonizes. */
static int
spawn_daemon_and_apply(const char *cli_arg)
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;

    if (pid == 0) {
        /* The CLI does the daemonizing; keep it off our process group and
         * quiet. */
        setsid();
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) {
            dup2(null, STDOUT_FILENO);
            dup2(null, STDERR_FILENO);
            close(null);
        }
        execlp("dimctl", "dimctl", cli_arg, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    for (int waited = 0; waited < 4000; waited += 100) {
        if (waitpid(pid, &status, WNOHANG) == pid)
            break;
        usleep(100 * 1000);
    }
    /* The CLI applies the level itself while starting the daemon, so the
     * job is usually done; confirm over the socket anyway. */
    return 0;
}

int
dimctl_set_percent(double percent)
{
    char arg[32];

    if (!(percent > 0.0)) percent = 0.1;   /* NaN-safe clamp */
    if (percent > 100.0)  percent = 100.0;

    if (percent >= DIMCTL_OFF_AT)
        return dimctl_park();

    snprintf(arg, sizeof(arg), "%.2f", percent);

    char cmd[64];
    snprintf(cmd, sizeof(cmd), "level %.6f", percent / 100.0);

    if (xchg(cmd, NULL, 0) == 0)
        return 0;

    /* No daemon yet: start one through the CLI and retry once. */
    spawn_daemon_and_apply(arg);

    struct timespec ts = { 0, 150 * 1000 * 1000 };
    nanosleep(&ts, NULL);

    return xchg(cmd, NULL, 0);
}

int
dimctl_park(void)
{
    char reply[64];

    if (xchg("hide", reply, sizeof(reply)) == 0)
        return 0;

    /* Nothing listening: that already is the parked state. */
    return access(socket_path(), F_OK) == 0 ? -1 : 0;
}

int
dimctl_off(void)
{
    char reply[64];

    if (xchg("off", reply, sizeof(reply)) == 0)
        return 0;

    /* Nothing listening: that is the same end state as "off". */
    return access(socket_path(), F_OK) == 0 ? -1 : 0;
}

int
dimctl_ping(void)
{
    char reply[64];
    return (xchg("status", reply, sizeof(reply)) == 0) ? 1 : 0;
}
