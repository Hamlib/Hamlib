/*
 *  Hamlib Interface - client connection handling in rigctld, rotctld and
 *  ampctld
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

/*
 * Each daemon serves every client on a thread of its own, with the main thread
 * accepting the next connection while earlier clients are still tearing down.
 * Two defects lived in that teardown, identically in all three daemons:
 *
 * - The client socket carried two stdio streams on one descriptor, so it was
 *   closed more than once. POSIX hands out the lowest free descriptor, so
 *   between those closes accept() could give the same number to a new client
 *   -- and the stray close then took that client's socket away from it. Under
 *   rapid connect/disconnect this dropped dozens of sessions per thousand.
 *
 * - The handler ended with pthread_exit(), which on glibc must dlopen
 *   libgcc_s.so.1 to unwind and calls abort() if it cannot, so one client's
 *   thread finishing could kill the daemon and every other client with it.
 *
 * The tests check what a client sees rather than what the daemon logs: every
 * session opened during heavy churn must get a proper answer to its query, and
 * the daemon must still be running at the end. A stray close on any session
 * fails the first; an abort fails the second.
 *
 * The abort itself cannot be provoked portably -- it needs glibc's dlopen of
 * libgcc_s to fail, and macOS never loads that library -- so these tests
 * catch it only if it happens during the run. The fix does not depend on it:
 * returning from a thread's start routine never involves the unwinder.
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#ifdef _WIN32

/* The daemons are started as child processes with fork()/execl(), which
 * Windows does not provide. The defects these tests guard were also
 * POSIX-side: the Windows builds open their streams through
 * _open_osfhandle() and close the socket differently. */
static void test_requires_posix_host(void)
{
    TEST_MSG("daemon client tests need fork(); skipped on this host");
    TEST_CHECK(1);
}

TEST_LIST =
{
    { "requires_posix_host", test_requires_posix_host },
    { NULL, NULL }
};

#else

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <hamlib/rig.h>

/* Sessions opened concurrently, and how many each thread opens in turn --
 * sized by measurement rather than guessed. With the double close put back,
 * sixteen threads of 150 dropped 8-25 sessions per daemon on every run; eight
 * threads dropped as few as one, close enough to zero that a reintroduced
 * bug could slip through. The whole suite still runs in under two seconds. */
#define CHURN_THREADS    16
#define CHURN_SESSIONS  150

/* Budgets, each for what it waits out:
 *
 * Reply: one short query to a dummy backend, which answers in well under a
 * millisecond; the budget covers a daemon a loaded runner has descheduled.
 *
 * Startup: the daemon has to exec, open its dummy backend and bind its port
 * before the first connect() can succeed. */
#define REPLY_TIMEOUT_MS    2000
#define STARTUP_TIMEOUT_MS  5000

struct daemon_spec
{
    const char *name;
    const char *query;      /* one line, answered with a number */
};

static const struct daemon_spec rigctld_spec = { "rigctld", "f\n" };
static const struct daemon_spec rotctld_spec = { "rotctld", "p\n" };
static const struct daemon_spec ampctld_spec = { "ampctld", "f\n" };

struct daemon_proc
{
    pid_t pid;
    int port;
    char log_path[64];
};


/* The daemons are built into tests/, next to this directory in both the
 * source build and make distcheck's build tree. */
static const char *daemon_path(const char *name)
{
    static char path[64];

    snprintf(path, sizeof(path), "../tests/%s", name);
    return access(path, X_OK) == 0 ? path : NULL;
}


static int pick_free_port(void)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    int port = -1;

    if (sock < 0)
    {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0
            && getsockname(sock, (struct sockaddr *)&addr, &len) == 0)
    {
        port = ntohs(addr.sin_port);
    }

    close(sock);
    return port;
}


static int connect_to(int port)
{
    struct sockaddr_in addr;
    int sock = socket(AF_INET, SOCK_STREAM, 0);

    if (sock < 0)
    {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        close(sock);
        return -1;
    }

    return sock;
}


static int daemon_alive(struct daemon_proc *proc)
{
    int status;

    return proc->pid > 0 && waitpid(proc->pid, &status, WNOHANG) == 0;
}


static void dump_log(const struct daemon_proc *proc)
{
    FILE *fp = fopen(proc->log_path, "r");
    char line[512];
    int lines = 0;

    if (fp == NULL)
    {
        return;
    }

    fprintf(stderr, "--- %s ---\n", proc->log_path);

    while (fgets(line, sizeof(line), fp) != NULL && lines++ < 60)
    {
        fputs(line, stderr);
    }

    fprintf(stderr, "--- end ---\n");
    fclose(fp);
}


static int start_daemon_once(const struct daemon_spec *spec,
                             struct daemon_proc *proc)
{
    const char *path = daemon_path(spec->name);
    char port_str[16];
    int waited;

    memset(proc, 0, sizeof(*proc));

    if (path == NULL)
    {
        TEST_MSG("%s is not built (expected at ../tests/%s)", spec->name,
                 spec->name);
        return -1;
    }

    proc->port = pick_free_port();

    if (proc->port < 0)
    {
        return -1;
    }

    snprintf(port_str, sizeof(port_str), "%d", proc->port);
    snprintf(proc->log_path, sizeof(proc->log_path), "%s-%d.log", spec->name,
             proc->port);

    proc->pid = fork();

    if (proc->pid < 0)
    {
        return -1;
    }

    if (proc->pid == 0)
    {
        /* -v keeps the daemon's own error reports, which is what explains a
         * failure here, without its per-command trace. */
        if (freopen(proc->log_path, "w", stderr) == NULL)
        {
            _exit(126);
        }

        /* Sessions still being torn down keep their client slots, and with
         * this many short sessions they reach the default limit of 32. Raise it,
         * so that a session the daemon turns away is not counted as dropped. */
        execl(path, spec->name, "-m", "1", "-t", port_str, "-N", "1024", "-v",
              (char *)NULL);
        _exit(127);
    }

    for (waited = 0; waited < STARTUP_TIMEOUT_MS; waited += 20)
    {
        int sock;

        if (!daemon_alive(proc))
        {
            TEST_MSG("%s exited during startup", spec->name);
            dump_log(proc);
            proc->pid = 0;
            return -1;
        }

        sock = connect_to(proc->port);

        if (sock >= 0)
        {
            close(sock);
            return 0;
        }

        usleep(20 * 1000);
    }

    TEST_MSG("%s did not accept connections within %d ms", spec->name,
             STARTUP_TIMEOUT_MS);
    return -1;
}


static void stop_daemon(struct daemon_proc *proc)
{
    if (proc->pid > 0)
    {
        kill(proc->pid, SIGTERM);
        waitpid(proc->pid, NULL, 0);
        proc->pid = 0;
    }

    /* A test artefact: left behind, it fails distcleancheck. */
    if (proc->log_path[0] != '\0')
    {
        unlink(proc->log_path);
        proc->log_path[0] = '\0';
    }
}


/* pick_free_port() checks the port on 127.0.0.1 and closes its socket before
 * the daemon binds the port on [::], so the port can already be in use on IPv6,
 * or be taken in between, and the daemon exits on the bind failure. Retry on a
 * fresh port, as start_rigctld_opt() in test_netrigctl_stream.c does. */
static int start_daemon(const struct daemon_spec *spec,
                        struct daemon_proc *proc)
{
    int attempt;

    for (attempt = 0; attempt < 3; attempt++)
    {
        if (start_daemon_once(spec, proc) == 0)
        {
            return 0;
        }

        stop_daemon(proc);
    }

    return -1;
}


enum session_result
{
    SESSION_ANSWERED,
    /* connect() itself failed. Says nothing about the daemon's teardown: a
     * client that has just closed thousands of connections holds their
     * ports in TIME_WAIT, and can run out of ephemeral ports to connect
     * from. */
    SESSION_NOT_CONNECTED,
    /* Connected, then no proper answer: dropped, reset, timed out, or an
     * error report. This is what a stray close does to a session. */
    SESSION_DROPPED
};

/* One session: connect, ask, read the first line of the answer, hang up.
 * Answered means the reply is a number -- the dummy backends' frequency and
 * position -- rather than an error report ("RPRT -n"). */
static enum session_result session(int port, const char *query)
{
    struct timeval tv;
    char reply[128];
    size_t got = 0;
    char *end;
    int sock = connect_to(port);
    int ok = 0;

    if (sock < 0)
    {
        return SESSION_NOT_CONNECTED;
    }

    tv.tv_sec = REPLY_TIMEOUT_MS / 1000;
    tv.tv_usec = (REPLY_TIMEOUT_MS % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (send(sock, query, strlen(query), 0) == (ssize_t)strlen(query))
    {
        while (got < sizeof(reply) - 1)
        {
            ssize_t n = recv(sock, reply + got, sizeof(reply) - 1 - got, 0);

            if (n <= 0)
            {
                break;
            }

            got += (size_t)n;

            if (memchr(reply, '\n', got) != NULL)
            {
                break;
            }
        }

        reply[got] = '\0';

        if (got > 0 && strncmp(reply, "RPRT", 4) != 0)
        {
            (void)strtod(reply, &end);
            ok = (end != reply);
        }
    }

    /* Hang up with a reset rather than an orderly close, so this end keeps
     * no TIME_WAIT: thousands of sessions a run, repeated, would otherwise
     * exhaust the ephemeral ports and fail connect() for reasons that have
     * nothing to do with the daemon. The daemon's session loop ends on the
     * reset exactly as it would on end-of-file, into the same teardown --
     * which is the code under test. */
    {
        struct linger lg = { 1, 0 };

        setsockopt(sock, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    }

    close(sock);
    return ok ? SESSION_ANSWERED : SESSION_DROPPED;
}


struct churn_ctx
{
    int port;
    const char *query;
    int dropped;
    int not_connected;
};

static void *churn_thread(void *arg)
{
    struct churn_ctx *c = arg;
    int i;

    for (i = 0; i < CHURN_SESSIONS; i++)
    {
        switch (session(c->port, c->query))
        {
        case SESSION_ANSWERED:      break;

        case SESSION_NOT_CONNECTED: c->not_connected++; break;

        case SESSION_DROPPED:       c->dropped++; break;
        }
    }

    return NULL;
}


/* Many short sessions at once: each thread's hang-ups are torn down while
 * other threads' connections are being accepted, which is the window a
 * stray close needs. Every one of them must still be answered. */
static void check_sessions_survive_churn(const struct daemon_spec *spec)
{
    struct daemon_proc proc;
    struct churn_ctx ctx[CHURN_THREADS];
    pthread_t th[CHURN_THREADS];
    int i, started = 0, dropped = 0, not_connected = 0;

    /* A session the daemon resets before our send() would otherwise raise
     * SIGPIPE, killing this test before stop_daemon() and leaving the daemon
     * running. Ignored, send() fails with EPIPE and the session is counted. */
    signal(SIGPIPE, SIG_IGN);

    if (start_daemon(spec, &proc) != 0)
    {
        stop_daemon(&proc);
        TEST_CHECK_(0, "could not start %s", spec->name);
        return;
    }

    for (i = 0; i < CHURN_THREADS; i++)
    {
        ctx[i].port = proc.port;
        ctx[i].query = spec->query;
        ctx[i].dropped = 0;
        ctx[i].not_connected = 0;

        if (pthread_create(&th[i], NULL, churn_thread, &ctx[i]) == 0)
        {
            started++;
        }
    }

    for (i = 0; i < started; i++)
    {
        pthread_join(th[i], NULL);
        dropped += ctx[i].dropped;
        not_connected += ctx[i].not_connected;
    }

    TEST_CHECK_(started == CHURN_THREADS, "only %d of %d client threads started",
                started, CHURN_THREADS);

    TEST_CHECK_(dropped == 0,
                "%d of %d %s sessions connected and then got no answer: a "
                "session's socket was closed from under it", dropped,
                started * CHURN_SESSIONS, spec->name);

    /* Not the bug this suite is about, but a run that could not connect has
     * not tested it either, so it must not pass quietly. */
    TEST_CHECK_(not_connected == 0,
                "%d of %d %s sessions could not connect at all -- a client-side "
                "or listen-queue problem, not the teardown", not_connected,
                started * CHURN_SESSIONS, spec->name);

    /* The daemon has to outlive its clients -- a client thread finishing must
     * never be able to take the process down. */
    TEST_CHECK_(daemon_alive(&proc), "%s exited during the churn", spec->name);

    if (dropped != 0 || not_connected != 0 || !daemon_alive(&proc))
    {
        dump_log(&proc);
    }

    stop_daemon(&proc);
}


void test_rigctld_sessions_survive_churn(void)
{
    check_sessions_survive_churn(&rigctld_spec);
}

void test_rotctld_sessions_survive_churn(void)
{
    check_sessions_survive_churn(&rotctld_spec);
}

void test_ampctld_sessions_survive_churn(void)
{
    check_sessions_survive_churn(&ampctld_spec);
}


/* How long a query from a well-behaved client may take while another client
 * has stopped reading its replies. The dummy backend answers in well under a
 * millisecond; a reply that waits on the stalled client's send timeout
 * (RIGCTLD_SEND_TIMEOUT_SECONDS, 2 s, once per blocked write) misses this. */
#define STALLED_NEIGHBOUR_BUDGET_MS 1000

/* At most this much command text is queued to the stalled client before
 * giving up on filling its buffers. */
#define STALL_FILL_LIMIT (32 * 1024 * 1024)

/* The stalled client's unread replies must stop growing for this long, and
 * must do so within the limit. */
#define STALL_SETTLED_MS      300
#define STALL_SETTLE_LIMIT_MS 10000

/* Monotonic milliseconds. 64-bit: configure builds with 64-bit time_t, so
 * seconds times 1000 can overflow a 32-bit long. */
static int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Unread reply bytes queued at this end of the socket. */
static int unread_bytes(int sock)
{
    int count = 0;

    if (ioctl(sock, FIONREAD, &count) != 0)
    {
        return -1;
    }

    return count;
}

/* Connect a client that never reads, and queue \\dump_caps requests to it
 * until no more fit. Each reply is about 10 KB, so the daemon's writes to
 * this client back up within a few dozen requests: once this end's receive
 * buffer has stopped filling, the daemon can only be filling its own send
 * buffer, which takes it a fraction of a second at most, and then it is
 * blocked on the write. Returns the socket, or -1 if that state could not be
 * reached. */
static int connect_stalled_client(int port)
{
    char block[4096];
    const char *request = "\\dump_caps\n";
    size_t request_len = strlen(request);
    size_t filled = 0;
    long queued = 0;
    int unread = 0;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    int64_t settled_since;
    int64_t started;

    if (sock < 0)
    {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0
            || fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK) != 0)
    {
        close(sock);
        return -1;
    }

    while (filled + request_len <= sizeof(block))
    {
        memcpy(block + filled, request, request_len);
        filled += request_len;
    }

    while (queued < STALL_FILL_LIMIT)
    {
        ssize_t n = send(sock, block, filled, 0);

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            break;
        }

        if (n < 0)
        {
            TEST_MSG("stalled client was disconnected after %ld bytes: %s",
                     queued, strerror(errno));
            close(sock);
            return -1;
        }

        queued += n;
    }

    started = now_ms();
    settled_since = started;

    while (now_ms() - started < STALL_SETTLE_LIMIT_MS)
    {
        int now_unread = unread_bytes(sock);

        if (now_unread < 0)
        {
            break;
        }

        if (now_unread != unread)
        {
            unread = now_unread;
            settled_since = now_ms();
        }
        else if (unread > 0 && now_ms() - settled_since >= STALL_SETTLED_MS)
        {
            return sock;
        }

        usleep(10 * 1000);
    }

    TEST_MSG("replies to the stalled client did not settle: %d bytes unread",
             unread);
    close(sock);
    return -1;
}

/* How long the daemon may take to give up on the stalled client and close
 * its connection. The close is what RIGCTLD_SEND_TIMEOUT_SECONDS is for;
 * this watchdog is deliberately not derived from it, so that a daemon that
 * never closes fails the test rather than the test's own timing. */
#define STALL_CLOSE_WATCHDOG_MS 15000

/* Wait for the daemon to close the stalled connection, seen from this end
 * as the socket reporting hang-up or an error (the daemon closes it with
 * unread requests pending, which resets the connection), and then read it
 * to the end. Nothing is read before that: reading would let the daemon's
 * blocked write go through, and the daemon would carry on serving. Returns
 * 0 once the connection has ended. */
static int wait_for_daemon_close(int sock)
{
    int64_t started = now_ms();
    char discard[4096];

    while (now_ms() - started < STALL_CLOSE_WATCHDOG_MS)
    {
        /* Request POLLIN (macOS XNU poll() ignores fds with events == 0 and
         * never delivers POLLHUP/POLLERR), with timeout 0 plus an explicit
         * sleep so already-queued replies don't spin the loop. */
        struct pollfd pfd = { .fd = sock, .events = POLLIN };

        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR)))
        {
            break;
        }

        usleep(50 * 1000);
    }

    if (now_ms() - started >= STALL_CLOSE_WATCHDOG_MS)
    {
        TEST_MSG("the daemon did not close the stalled connection within %d ms",
                 STALL_CLOSE_WATCHDOG_MS);
        return -1;
    }

    while (now_ms() - started < STALL_CLOSE_WATCHDOG_MS)
    {
        ssize_t n = recv(sock, discard, sizeof(discard), MSG_DONTWAIT);

        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK
                       && errno != EINTR))
        {
            return 0;
        }

        if (n < 0)
        {
            usleep(10 * 1000);
        }
    }

    TEST_MSG("the stalled connection kept delivering replies after hang-up");
    return -1;
}

/* A client that sends requests but never reads its replies must not hold up
 * other clients: rigctld prepares each reply under the rig lock and sends it
 * after releasing it, so only the stalled client's own thread blocks, and
 * the daemon then closes that client's connection. */
void test_rigctld_stalled_client_does_not_block_others(void)
{
    struct daemon_proc proc;
    int stalled;
    int64_t started;
    int64_t elapsed;
    enum session_result result;

    signal(SIGPIPE, SIG_IGN);

    if (start_daemon(&rigctld_spec, &proc) != 0)
    {
        stop_daemon(&proc);
        TEST_CHECK_(0, "could not start rigctld");
        return;
    }

    stalled = connect_stalled_client(proc.port);

    if (!TEST_CHECK_(stalled >= 0, "could not stall a client"))
    {
        dump_log(&proc);
        stop_daemon(&proc);
        return;
    }

    started = now_ms();
    result = session(proc.port, rigctld_spec.query);
    elapsed = now_ms() - started;

    TEST_CHECK_(result == SESSION_ANSWERED,
                "the other client's query was not answered (%d)", result);
    TEST_CHECK_(elapsed <= STALLED_NEIGHBOUR_BUDGET_MS,
                "the other client waited %lld ms behind the stalled client",
                (long long)elapsed);
    TEST_CHECK_(daemon_alive(&proc), "rigctld exited");

    if (result != SESSION_ANSWERED || elapsed > STALLED_NEIGHBOUR_BUDGET_MS)
    {
        dump_log(&proc);
    }

    if (!TEST_CHECK_(wait_for_daemon_close(stalled) == 0,
                     "the daemon did not close the stalled connection"))
    {
        dump_log(&proc);
    }

    TEST_CHECK_(daemon_alive(&proc), "rigctld exited");
    close(stalled);
    stop_daemon(&proc);
}


/* Watchdog for each step of an exchange with the daemon: a prompt or a
 * reply that does not arrive at all, which is the failure looked for. */
#define EXCHANGE_TIMEOUT_MS 5000

/* The prompts rigctl_parse() sends for a dummy memory channel in
 * extended-response mode, in order, and the value each is answered with. */
static const struct
{
    const char *prompt;
    const char *value;
} channel_fields[] =
{
    { "Bank Num: ", "0\n" },
    { "ant: ", "1\n" },
    { "Frequency: ", "14250000\n" },
    { "mode (FM,LSB,etc...): ", "USB\n" },
    { "width: ", "2400\n" },
    { "tx freq: ", "14250000\n" },
    { "tx mode (FM,LSB,etc...): ", "USB\n" },
    { "tx width: ", "2400\n" },
    { "split (0,1): ", "0\n" },
    { "rptr shift (+-0): ", "0\n" },
    { "rptr offset: ", "0\n" },
    { "tuning step: ", "0\n" },
    { "rit (Hz,0=off): ", "0\n" },
    { "xit (Hz,0=off): ", "0\n" },
    { "funcs: ", "0\n" },
    { "ctcss tone freq in tenth of Hz (0=off): ", "0\n" },
    { "ctcss sql freq in tenth of Hz (0=off): ", "0\n" },
    { "dcs code: ", "0\n" },
    { "dcs sql: ", "0\n" },
    { "scan group: ", "0\n" },
    { "flags: ", "0\n" },
    { "channel desc: ", "prompted\n" },
};

/* Why the last read from the daemon gave up, for the check that reports it. */
static char exchange_failure[256];

/* Read from the daemon until `expected` has arrived after the text already
 * consumed (the daemon may send several pieces in one segment), or the
 * watchdog fires. Returns 0 when it has, with `*consumed` moved past it. */
static int read_until(int sock, char *buf, size_t size, size_t *got,
                      size_t *consumed, const char *expected)
{
    for (;;)
    {
        const char *found;
        ssize_t n;

        buf[*got] = '\0';
        found = strstr(buf + *consumed, expected);

        if (found != NULL)
        {
            *consumed = (size_t)(found - buf) + strlen(expected);
            return 0;
        }

        if (*got >= size - 1)
        {
            snprintf(exchange_failure, sizeof(exchange_failure),
                     "no room for the daemon's reply after %zu bytes", *got);
            return -1;
        }

        n = recv(sock, buf + *got, size - 1 - *got, 0);

        if (n <= 0)
        {
            buf[*got] = '\0';
            snprintf(exchange_failure, sizeof(exchange_failure),
                     "waiting for '%s': %s after '%s'", expected,
                     n == 0 ? "connection closed" : strerror(errno), buf);
            return -1;
        }

        *got += (size_t)n;
    }
}

/* A set_channel in extended-response mode prompts for each field of the
 * channel, and a client sends each value only once it has seen the prompt.
 * rigctld buffers replies until the rig lock is released, so the header and
 * the prompts, written before the values are read, have to be delivered
 * before the daemon waits for the client. */
void test_rigctld_set_channel_prompts_reach_the_client(void)
{
    struct daemon_proc proc;
    struct timeval tv = { EXCHANGE_TIMEOUT_MS / 1000,
                          (EXCHANGE_TIMEOUT_MS % 1000) * 1000 };
    const char *command = "+\\set_channel 1\n";
    char buf[4096];
    size_t got = 0;
    size_t consumed = 0;
    size_t i;
    int sock;

    signal(SIGPIPE, SIG_IGN);

    if (start_daemon(&rigctld_spec, &proc) != 0)
    {
        stop_daemon(&proc);
        TEST_CHECK_(0, "could not start rigctld");
        return;
    }

    sock = connect_to(proc.port);

    if (!TEST_CHECK_(sock >= 0, "could not connect to rigctld"))
    {
        stop_daemon(&proc);
        return;
    }

    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    TEST_CHECK(send(sock, command, strlen(command), 0)
               == (ssize_t)strlen(command));

    if (!TEST_CHECK_(read_until(sock, buf, sizeof(buf), &got, &consumed,
                                "set_channel: 1\n") == 0,
                     "the extended response header did not arrive: %s",
                     exchange_failure))
    {
        dump_log(&proc);
        close(sock);
        stop_daemon(&proc);
        return;
    }

    for (i = 0; i < sizeof(channel_fields) / sizeof(channel_fields[0]); i++)
    {
        const char *value = channel_fields[i].value;

        if (!TEST_CHECK_(read_until(sock, buf, sizeof(buf), &got, &consumed,
                                    channel_fields[i].prompt) == 0,
                         "prompt %zu '%s' did not arrive: %s", i,
                         channel_fields[i].prompt, exchange_failure))
        {
            dump_log(&proc);
            close(sock);
            stop_daemon(&proc);
            return;
        }

        TEST_CHECK(send(sock, value, strlen(value), 0) == (ssize_t)strlen(value));
    }

    /* Every value was read and the command ran: the dummy backend's own
     * verdict on the channel (it wants ext_levels) is not the point here. */
    got = 0;
    consumed = 0;

    if (!TEST_CHECK_(read_until(sock, buf, sizeof(buf), &got, &consumed, "\n") == 0
                     && strncmp(buf, "RPRT ", 5) == 0,
                     "set_channel was not answered with a status: '%s' %s",
                     buf, exchange_failure))
    {
        dump_log(&proc);
    }

    close(sock);
    stop_daemon(&proc);
}


/* Send one line and read the reply up to and including its "RPRT" line
 * (extended-response replies have several lines before it). Returns 0 with
 * the reply in `buf`. */
static int exchange(int sock, const char *line, char *buf, size_t size)
{
    size_t got = 0;

    if (send(sock, line, strlen(line), 0) != (ssize_t)strlen(line))
    {
        snprintf(exchange_failure, sizeof(exchange_failure), "send: %s",
                 strerror(errno));
        return -1;
    }

    buf[0] = '\0';

    for (;;)
    {
        const char *rprt = strstr(buf, "RPRT ");
        ssize_t n;

        if (rprt != NULL && strchr(rprt, '\n') != NULL)
        {
            return 0;
        }

        if (got >= size - 1)
        {
            snprintf(exchange_failure, sizeof(exchange_failure),
                     "no room for the daemon's reply after %zu bytes", got);
            return -1;
        }

        n = recv(sock, buf + got, size - 1 - got, 0);

        if (n <= 0)
        {
            snprintf(exchange_failure, sizeof(exchange_failure),
                     "waiting for the status of '%s': %s", line,
                     n == 0 ? "connection closed" : strerror(errno));
            return -1;
        }

        got += (size_t)n;
        buf[got] = '\0';
    }
}

/* A request that fails in the daemon itself, here a set_channel on a channel
 * the rig has no capabilities for, is reported to its client and nothing
 * more: the rig is not reopened, so another client's stream, which a reopen
 * would close, stays open. */
void test_rigctld_request_failure_keeps_other_streams(void)
{
    struct daemon_proc proc;
    struct timeval tv = { EXCHANGE_TIMEOUT_MS / 1000,
                          (EXCHANGE_TIMEOUT_MS % 1000) * 1000 };
    char reply[2048];
    char status_command[64];
    const char *id_text;
    int stream_id = -1;
    int streamer;
    int other;

    signal(SIGPIPE, SIG_IGN);

    if (start_daemon(&rigctld_spec, &proc) != 0)
    {
        stop_daemon(&proc);
        TEST_CHECK_(0, "could not start rigctld");
        return;
    }

    streamer = connect_to(proc.port);
    other = connect_to(proc.port);

    if (!TEST_CHECK_(streamer >= 0 && other >= 0, "could not connect to rigctld"))
    {
        stop_daemon(&proc);
        return;
    }

    setsockopt(streamer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(other, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (!TEST_CHECK_(exchange(streamer, "+\\stream_open AUDIO_RX PCM_S16 48000\n",
                              reply, sizeof(reply)) == 0
                     && (id_text = strstr(reply, "stream_id: ")) != NULL
                     && sscanf(id_text, "stream_id: %d", &stream_id) == 1,
                     "stream_open failed: '%s' %s", reply, exchange_failure))
    {
        dump_log(&proc);
        close(streamer);
        close(other);
        stop_daemon(&proc);
        return;
    }

    TEST_CHECK_(exchange(other, "\\set_channel 99\n", reply, sizeof(reply)) == 0
                && strcmp(reply, "RPRT -2\n") == 0,
                "set_channel on an unknown channel got '%s' %s", reply,
                exchange_failure);

    snprintf(status_command, sizeof(status_command), "+\\stream_status %d\n",
             stream_id);

    if (!TEST_CHECK_(exchange(streamer, status_command, reply, sizeof(reply)) == 0
                     && strstr(reply, "RPRT 0\n") != NULL,
                     "the other client's stream %d did not survive: '%s' %s",
                     stream_id, reply, exchange_failure))
    {
        dump_log(&proc);
    }

    TEST_CHECK_(daemon_alive(&proc), "rigctld exited");
    close(streamer);
    close(other);
    stop_daemon(&proc);
}


TEST_LIST =
{
    { "rigctld_sessions_survive_churn", test_rigctld_sessions_survive_churn },
    { "rigctld_stalled_client_does_not_block_others",
      test_rigctld_stalled_client_does_not_block_others },
    { "rigctld_set_channel_prompts_reach_the_client",
      test_rigctld_set_channel_prompts_reach_the_client },
    { "rigctld_request_failure_keeps_other_streams",
      test_rigctld_request_failure_keeps_other_streams },
    { "rotctld_sessions_survive_churn", test_rotctld_sessions_survive_churn },
    { "ampctld_sessions_survive_churn", test_ampctld_sessions_survive_churn },
    { NULL, NULL }
};

#endif  /* _WIN32 */
