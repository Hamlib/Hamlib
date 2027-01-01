/*
 *  Hamlib Netrigctl backend - main file
 *  Copyright (c) 2001-2010 by Stephane Fillod
 *
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#include "hamlib/config.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>  /* String function definitions */
#include <unistd.h>  /* UNIX standard function definitions */
#ifndef _WIN32
#include <poll.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "rig_internal.h"
#include "iofunc.h"
#include "misc.h"
#include "rigctl_protocol.h"
#include "gps_text.h"

#include "dummy.h"
#include "dummy_common.h"
#include "stream.h"
#include "stream_net.h"
#include "stream_proto.h"
#include "stream_convert.h"

#define CMD_MAX 64
#define BUF_MAX 1024
#define NETRIGCTL_DRAIN_RECLAIM_MAX_MS 1500
#define NETRIGCTL_DRAIN_RECLAIM_LATE_MS 250
#define NETRIGCTL_DRAIN_RESYNC_MAX_LINES 64
#define NETRIGCTL_DRAIN_CLOSE_POLL_MS 10
/* The \get_position answer has fewer lines; a newer server may add some */
#define NETRIGCTL_POSITION_MAX_LINES 64

#define CHKSCN1ARG(a) if ((a) != 1) return -RIG_EPROTO; else do {} while(0)

enum netrigctl_drain_phase
{
    NETRIGCTL_DRAIN_IDLE = 0,
    NETRIGCTL_DRAIN_WAIT_FIRST,
    NETRIGCTL_DRAIN_WAIT_RPRT,
};

struct netrigctl_priv_data
{
    vfo_t vfo_curr;
    int rigctld_vfo_mode;
    vfo_t rx_vfo;
    vfo_t tx_vfo;
    char parm_value[BUF_MAX];
    /* This handle's view of the caps: the model's caps with the tone lists
     * the server advertised.  rig->caps points here while the handle lives;
     * the model's caps are shared between handles and never written. */
    struct rig_caps caps;
    struct rig_caps *model_caps;
    /* The server rig's tones, with room for the 0 terminator. */
    tone_t ctcss_list[CTCSS_LIST_SIZE + 1];
    tone_t dcs_list[DCS_LIST_SIZE + 1];
    /* The string parm granularities the server advertised (BANDSELECT,
     * KEYERTYPE), which this handle's caps and state point at. */
    char *parm_strings[RIG_SETTING_MAX];
    /* Unfinished stream_drain reply state on the shared TCP control socket. */
    enum netrigctl_drain_phase pending_drain_phase;
    int pending_drain_stream_id;
    uint32_t pending_drain_gen;
    int64_t pending_drain_sent_ms;
    int pending_drain_skipped;
    char pending_drain_buf[BUF_MAX];
    size_t pending_drain_len;
    /* Completed drain status reclaimed while serving another command, cached
     * so the next stream_drain() for the same stream/generation sees it
     * instead of sending a duplicate \stream_drain. */
    int reclaimed_drain_valid;
    int reclaimed_drain_stream_id;
    uint32_t reclaimed_drain_gen;
    int reclaimed_drain_status;
    /* Non-zero (negative Hamlib error) if control-socket framing is out of
     * sync until the next netrigctl_open(). */
    int control_desync_err;
    /* The server said has_get_position=1.  An older one says nothing, and
     * gives no reply at all to \get_position. */
    int has_get_position;
};

static void netrigctl_reset_pending_drain(struct netrigctl_priv_data *priv)
{
    if (!priv)
    {
        return;
    }

    priv->pending_drain_phase = NETRIGCTL_DRAIN_IDLE;
    priv->pending_drain_stream_id = -1;
    priv->pending_drain_gen = 0;
    priv->pending_drain_sent_ms = 0;
    priv->pending_drain_skipped = 0;
    priv->pending_drain_len = 0;
}

static void netrigctl_clear_reclaimed_drain(struct netrigctl_priv_data *priv)
{
    if (!priv)
    {
        return;
    }

    priv->reclaimed_drain_valid = 0;
    priv->reclaimed_drain_stream_id = -1;
    priv->reclaimed_drain_gen = 0;
    priv->reclaimed_drain_status = RIG_OK;
}

static void netrigctl_cache_reclaimed_drain(struct netrigctl_priv_data *priv,
        int stream_id, uint32_t gen,
        int status)
{
    /* -RIG_ETIMEOUT is a point-in-time "still draining" status from rigctld's
     * internal drain cap, never a persistent result for this write generation. */
    if (!priv || status == -RIG_ETIMEOUT)
    {
        return;
    }

    priv->reclaimed_drain_valid = 1;
    priv->reclaimed_drain_stream_id = stream_id;
    priv->reclaimed_drain_gen = gen;
    priv->reclaimed_drain_status = status;
}

static void netrigctl_reset_drain_state(struct netrigctl_priv_data *priv)
{
    if (!priv)
    {
        return;
    }

    netrigctl_reset_pending_drain(priv);
    netrigctl_clear_reclaimed_drain(priv);
    priv->control_desync_err = RIG_OK;
}

static int netrigctl_reclaim_late_wait_ms(const hamlib_port_t *rp)
{
    if (!rp || rp->timeout < 0
            || rp->timeout > NETRIGCTL_DRAIN_RECLAIM_LATE_MS)
    {
        return NETRIGCTL_DRAIN_RECLAIM_LATE_MS;
    }

    return rp->timeout;
}

static int64_t netrigctl_reclaim_deadline_locked(
    const RIG *rig, const struct netrigctl_priv_data *priv, int closing)
{
    const struct rig_state *rs = STATE(rig);
    const hamlib_port_t *rp = RIGPORT(rig);
    int64_t now_ms = rig_monotonic_ms();
    int64_t base_deadline = priv->pending_drain_sent_ms
                            + NETRIGCTL_DRAIN_RECLAIM_MAX_MS;

    if (closing)
    {
        int want_power_off = rs->auto_power_off && rs->comm_state;
        return (want_power_off && base_deadline > now_ms)
               ? base_deadline : now_ms;
    }

    int64_t deadline_ms = now_ms + netrigctl_reclaim_late_wait_ms(rp);
    return base_deadline > deadline_ms ? base_deadline : deadline_ms;
}

/* Frees the advertised string for parm idx and the pointers to it. */
static void netrigctl_forget_parm_string(RIG *rig, int idx)
{
    struct netrigctl_priv_data *priv = STATE(rig)->priv;

    if (priv->parm_strings[idx] != NULL)
    {
        free(priv->parm_strings[idx]);
        priv->parm_strings[idx] = NULL;
        rig->caps->parm_gran[idx].step.s = NULL;
        STATE(rig)->parm_gran[idx].step.s = NULL;
    }
}

static int parse_rprt_status_checked(const char *response, int *status_out)
{
    const char *token = response + strlen(NETRIGCTL_RET);
    char *end;
    long status;

    errno = 0;
    status = strtol(token, &end, 10);

    if (errno == ERANGE || end == token || status > 0 || status < INT_MIN)
    {
        return -RIG_EPROTO;
    }

    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
    {
        ++end;
    }

    if (*end != '\0')
    {
        return -RIG_EPROTO;
    }

    if (status_out)
    {
        *status_out = (int)status;
    }

    return RIG_OK;
}

static int parse_rprt_status(const char *response)
{
    int status = -RIG_EPROTO;

    if (parse_rprt_status_checked(response, &status) != RIG_OK)
    {
        return -RIG_EPROTO;
    }

    return status;
}

static int parse_protocol_uint(const char *token, unsigned int *value)
{
    char *end;
    unsigned long parsed;

    if (token == NULL || value == NULL || token[0] == '-')
    {
        return -RIG_EPROTO;
    }

    errno = 0;
    parsed = strtoul(token, &end, 10);

    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
    {
        ++end;
    }

    if (errno == ERANGE || end == token || *end != '\0' || parsed > UINT_MAX)
    {
        return -RIG_EPROTO;
    }

    *value = (unsigned int)parsed;
    return RIG_OK;
}

int netrigctl_get_vfo_mode(RIG *rig)
{
    struct netrigctl_priv_data *priv;
    priv = (struct netrigctl_priv_data *)STATE(rig)->priv;
    return priv->rigctld_vfo_mode;
}

static int netrigctl_wait_control(int fd, int writing, int64_t deadline_ms,
                                  const RIG *cancel_rig)
{
    for (;;)
    {
        if (cancel_rig && rig_is_closing(cancel_rig))
        {
            return -RIG_ENAVAIL;
        }

        int64_t remaining_ms = deadline_ms - rig_monotonic_ms();
        int wait_ms = remaining_ms < 0 ? 0 :
                      remaining_ms > INT_MAX ? INT_MAX : (int)remaining_ms;
        /* Rig teardown waits for active stream calls before closing the port. */
        int check_close = cancel_rig && wait_ms > NETRIGCTL_DRAIN_CLOSE_POLL_MS;

        if (check_close)
        {
            wait_ms = NETRIGCTL_DRAIN_CLOSE_POLL_MS;
        }

#ifdef _WIN32
        fd_set ready_fds;
        fd_set error_fds;
        struct timeval timeout = { wait_ms / 1000, (wait_ms % 1000) * 1000 };
        SOCKET socket_fd = (SOCKET)fd;
        FD_ZERO(&ready_fds);
        FD_ZERO(&error_fds);
        FD_SET(socket_fd, &ready_fds);
        FD_SET(socket_fd, &error_fds);

        int ready = select(0, writing ? NULL : &ready_fds,
                           writing ? &ready_fds : NULL, &error_fds, &timeout);

        if (ready > 0)
        {
            return FD_ISSET(socket_fd, &ready_fds) ? RIG_OK : -RIG_EIO;
        }

        int interrupted = ready < 0 && WSAGetLastError() == WSAEINTR;
#else
        struct pollfd pfd = { .fd = fd, .events = writing ? POLLOUT : POLLIN };
        int ready = poll(&pfd, 1, wait_ms);

        if (ready > 0)
        {
            if (pfd.revents & POLLNVAL)
            {
                return -RIG_EIO;
            }

            return (pfd.revents & POLLERR) && !(pfd.revents & pfd.events)
                   ? -RIG_EIO : RIG_OK;
        }

        int interrupted = ready < 0 && errno == EINTR;
#endif

        if (ready == 0 && check_close)
        {
            continue;
        }

        if (!interrupted)
        {
            return ready == 0 ? -RIG_ETIMEOUT : -RIG_EIO;
        }

        if (rig_monotonic_ms() >= deadline_ms)
        {
            return -RIG_ETIMEOUT;
        }
    }
}

/* A partial command cannot be left for a later CAT write to complete. */
static int netrigctl_send_drain_locked(const RIG *rig, int fd,
                                      const char *command, int length,
                                      int64_t deadline_ms)
{
    int sent = 0;
    int ret = RIG_OK;

#ifdef _WIN32
    SOCKET socket_fd = (SOCKET)fd;
    unsigned long nonblocking = 1;

    if (ioctlsocket(socket_fd, FIONBIO, &nonblocking) == SOCKET_ERROR)
    {
        return -RIG_EIO;
    }
#endif

    do
    {
#ifdef _WIN32
        int n = send(socket_fd, command + sent, length - sent, 0);
        int error = n < 0 ? WSAGetLastError() : 0;
        int retry = error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
        ssize_t n = send(fd, command + sent, (size_t)(length - sent), MSG_DONTWAIT);
        int retry = n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
#endif

        if (n > 0)
        {
            sent += (int)n;
        }
        else if (retry)
        {
            ret = netrigctl_wait_control(fd, 1, deadline_ms, rig);
        }
        else
        {
            ret = -RIG_EIO;
        }
    }
    while (ret == RIG_OK && sent < length && rig_monotonic_ms() < deadline_ms);

#ifdef _WIN32
    /* Ordinary CAT still uses the blocking socket. */
    nonblocking = 0;

    if (ioctlsocket(socket_fd, FIONBIO, &nonblocking) == SOCKET_ERROR)
    {
        return -RIG_EIO;
    }
#endif

    if (sent == length || ret == -RIG_EIO)
    {
        return ret;
    }

    if (sent != 0)
    {
        return -RIG_EIO;
    }

    return ret == RIG_OK ? -RIG_ETIMEOUT : ret;
}

/*
 * Read one '\n'-terminated line from the TCP control socket up to deadline_ms,
 * preserving partial bytes in buf[0..*len-1] on timeout or cancellation.
 */
static int netrigctl_read_line_until(hamlib_port_t *rp, char *buf, size_t cap,
                                     size_t *len, int64_t deadline_ms,
                                     const RIG *cancel_rig)
{
    if (!rp || rp->fd < 0 || !buf || cap < 2 || !len)
    {
        return -RIG_EIO;
    }

    while (*len < cap - 1)
    {
        int ready = netrigctl_wait_control(rp->fd, 0, deadline_ms, cancel_rig);

        if (ready != RIG_OK)
        {
            return ready;
        }

        char ch;
#ifdef _WIN32
        int n = recv((SOCKET)rp->fd, &ch, 1, 0);

        if (n < 0)
        {
            int werr = WSAGetLastError();

            if (werr == WSAEINTR || werr == WSAEWOULDBLOCK)
            {
                continue;
            }

            return -RIG_EIO;
        }
#else
        ssize_t n = recv(rp->fd, &ch, 1, 0);

        if (n < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }

            return -RIG_EIO;
        }
#endif

        if (n == 0)
        {
            return -RIG_EIO;
        }

        buf[(*len)++] = ch;

        if (ch == '\n')
        {
            buf[*len] = '\0';
            return (int)(*len);
        }
    }

    buf[cap - 1] = '\0';
    return -RIG_EPROTO;
}

/*
 * Advance an in-flight stream_drain reply up to deadline_ms.
 * Caller holds rig_lock(rig, 1).
 * Returns RIG_OK when the full reply was consumed and sets *rprt_status to the
 * parsed RPRT code. Timeout and cancellation leave pending state intact.
 */
static int netrigctl_step_pending_drain_locked(RIG *rig, int64_t deadline_ms,
                                               int interrupt_on_close,
                                               int *rprt_status)
{
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);

    if (rprt_status)
    {
        *rprt_status = RIG_OK;
    }

    if (!priv)
    {
        return RIG_OK;
    }

    if (priv->control_desync_err != RIG_OK)
    {
        return priv->control_desync_err;
    }

    while (priv->pending_drain_phase != NETRIGCTL_DRAIN_IDLE)
    {
        int ret = netrigctl_read_line_until(rp, priv->pending_drain_buf,
                                            sizeof(priv->pending_drain_buf),
                                            &priv->pending_drain_len,
                                            deadline_ms,
                                            interrupt_on_close ? rig : NULL);

        if (ret == -RIG_ETIMEOUT || ret == -RIG_ENAVAIL)
        {
            return ret;
        }

        if (ret < 0)
        {
            netrigctl_reset_pending_drain(priv);
            priv->control_desync_err = ret;
            return ret;
        }

        if (priv->pending_drain_phase == NETRIGCTL_DRAIN_WAIT_FIRST)
        {
            if (strncmp(priv->pending_drain_buf, "stream_drain:", 13) == 0)
            {
                priv->pending_drain_phase = NETRIGCTL_DRAIN_WAIT_RPRT;
                priv->pending_drain_len = 0;
                priv->pending_drain_skipped = 0;
                continue;
            }

            priv->pending_drain_len = 0;
            priv->pending_drain_skipped++;
            rig_debug(RIG_DEBUG_WARN,
                      "%s: skipping unexpected line before stream_drain echo (%d/%d)\n",
                      __func__, priv->pending_drain_skipped,
                      NETRIGCTL_DRAIN_RESYNC_MAX_LINES);

            if (priv->pending_drain_skipped > NETRIGCTL_DRAIN_RESYNC_MAX_LINES)
            {
                netrigctl_reset_pending_drain(priv);
                priv->control_desync_err = -RIG_EPROTO;
                return -RIG_EPROTO;
            }

            continue;
        }

        if (strncmp(priv->pending_drain_buf, NETRIGCTL_RET,
                    strlen(NETRIGCTL_RET)) != 0)
        {
            priv->pending_drain_len = 0;
            priv->pending_drain_skipped++;
            rig_debug(RIG_DEBUG_WARN,
                      "%s: skipping non-RPRT line after stream_drain echo (%d/%d)\n",
                      __func__, priv->pending_drain_skipped,
                      NETRIGCTL_DRAIN_RESYNC_MAX_LINES);

            if (priv->pending_drain_skipped > NETRIGCTL_DRAIN_RESYNC_MAX_LINES)
            {
                netrigctl_reset_pending_drain(priv);
                priv->control_desync_err = -RIG_EPROTO;
                return -RIG_EPROTO;
            }

            continue;
        }

        int parsed = RIG_OK;
        int parse_ret = parse_rprt_status_checked(priv->pending_drain_buf,
                                                  &parsed);
        netrigctl_reset_pending_drain(priv);

        /* The RPRT terminator line has been consumed so the control socket is
         * back in step; report a malformed status payload through rprt_status
         * rather than failing an unrelated reclaiming command. */
        if (rprt_status)
        {
            *rprt_status = (parse_ret == RIG_OK) ? parsed : -RIG_EPROTO;
        }

        return RIG_OK;
    }

    return RIG_OK;
}

/*
 * Ensure any unfinished stream_drain reply is fully consumed before another
 * CAT command writes to the shared TCP control connection.
 * Caller holds rig_lock(rig, 1).
 */
static int netrigctl_reclaim_pending_drain_locked(RIG *rig, int cache_status)
{
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;

    if (!priv)
    {
        return RIG_OK;
    }

    if (priv->control_desync_err != RIG_OK)
    {
        return priv->control_desync_err;
    }

    if (priv->pending_drain_phase == NETRIGCTL_DRAIN_IDLE)
    {
        return RIG_OK;
    }

    int pending_stream_id = priv->pending_drain_stream_id;
    uint32_t pending_gen = priv->pending_drain_gen;
    int closing = rig_is_closing(rig);
    int64_t deadline_ms = netrigctl_reclaim_deadline_locked(rig, priv, closing);
    int rprt_status = RIG_OK;
    int ret = netrigctl_step_pending_drain_locked(rig, deadline_ms, 0,
        &rprt_status);

    if (ret == RIG_OK)
    {
        if (cache_status)
        {
            netrigctl_cache_reclaimed_drain(priv, pending_stream_id,
                                            pending_gen, rprt_status);
        }

        return RIG_OK;
    }

    if (closing)
    {
        netrigctl_reset_pending_drain(priv);
        priv->control_desync_err = ret;
    }

    rig_debug(RIG_DEBUG_WARN,
              "%s: pending stream_drain reply not completed (%s)\n",
              __func__, rigerror2(ret));
    return ret;
}

static int netrigctl_raw_prepare(RIG *rig, const unsigned char *send,
                                 int send_len)
{
    (void)send;
    (void)send_len;
    return netrigctl_reclaim_pending_drain_locked(rig, 1);
}

/*
 * Coordinate rig_flush()/rig_flush_force() on the control socket with any
 * pending stream_drain reply. Caller holds rig_lock(rig, 1).
 * Returns non-zero to allow network_flush(rp), or 0 to suppress it while a
 * drain reply is still in flight or the socket is desynchronized.
 */
static int netrigctl_network_flush_prepare(RIG *rig, hamlib_port_t *rp)
{
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;

    if (!priv || rp != RIGPORT(rig))
    {
        return 1;
    }

    if (priv->control_desync_err == RIG_OK
            && priv->pending_drain_phase != NETRIGCTL_DRAIN_IDLE)
    {
        int pending_stream_id = priv->pending_drain_stream_id;
        uint32_t pending_gen = priv->pending_drain_gen;
        int rprt_status = RIG_OK;
        int ret = netrigctl_step_pending_drain_locked(rig, rig_monotonic_ms(), 0,
            &rprt_status);

        if (ret == RIG_OK)
        {
            netrigctl_cache_reclaimed_drain(priv, pending_stream_id,
                                            pending_gen, rprt_status);
        }
    }

    return priv->control_desync_err == RIG_OK
           && priv->pending_drain_phase == NETRIGCTL_DRAIN_IDLE;
}

/*
 * Helper function with protocol return code parsing
 */
static int netrigctl_transaction_internal(RIG *rig, char *cmd, int len,
        char *buf, int sensitive)
{
    int ret;
    hamlib_port_t *rp = RIGPORT(rig);

    if (buf)
    {
        buf[0] = '\0';
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called len=%d\n", __func__, len);

    rig_lock(rig, 1);

    /* Consume any late stream_drain reply before flushing/writing a new CAT
     * command so its RPRT cannot be mistaken for this command's reply. */
    ret = netrigctl_reclaim_pending_drain_locked(rig, 1);

    if (ret != RIG_OK)
    {
        rig_lock(rig, 0);
        return ret;
    }

    /* flush anything in the read buffer before command is sent */
    rig_flush(rp);

    ret = sensitive ? write_block_sensitive(rp, (unsigned char *) cmd, len)
          : write_block(rp, (unsigned char *) cmd, len);

    if (ret != RIG_OK)
    {
        rig_lock(rig, 0);
        return ret;
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);
    rig_lock(rig, 0);

    if (ret < 0)
    {
        return ret;
    }

    if (strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0)
    {
        return parse_rprt_status(buf);
    }

    return ret;
}

static int netrigctl_transaction(RIG *rig, char *cmd, int len, char *buf)
{
    return netrigctl_transaction_internal(rig, cmd, len, buf, 0);
}

/* this will fill vfostr with the vfo value if the vfo mode is enabled
 * otherwise string will be null terminated
 * this allows us to use the string in snprintf in either mode
 */
static int netrigctl_vfostr(RIG *rig, char *vfostr, int len, vfo_t vfo)
{
    struct netrigctl_priv_data *priv;

    rig_debug(RIG_DEBUG_TRACE, "%s: called vfo=%s\n", __func__, rig_strvfo(vfo));

    if (len < 5)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: len must be >=5, len=%d\n", __func__, len);
        return -RIG_EPROTO;
    }

    vfostr[0] = 0;

    priv = (struct netrigctl_priv_data *)STATE(rig)->priv;

    if (vfo == RIG_VFO_CURR)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: vfo==RIG_VFO_CURR, curr=%s\n", __func__,
                  rig_strvfo(priv->vfo_curr));
        vfo = priv->vfo_curr;

        if (vfo == RIG_VFO_NONE) { vfo = RIG_VFO_A; }
    }
    else if (vfo == RIG_VFO_RX) { vfo = priv->rx_vfo; }
    else if (vfo == RIG_VFO_TX) { vfo = priv->tx_vfo; }

    rig_debug(RIG_DEBUG_TRACE, "%s: vfo_opt=%d\n", __func__, STATE(rig)->vfo_opt);

    if (STATE(rig)->vfo_opt || priv->rigctld_vfo_mode)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: vfo_opt vfo=%u\n", __func__, vfo);
        char *myvfo;

        switch (vfo)
        {
        case RIG_VFO_B: myvfo = "VFOB"; break;

        case RIG_VFO_C: myvfo = "VFOC"; break;

        case RIG_VFO_MAIN: myvfo = "Main"; break;

        case RIG_VFO_MAIN_A: myvfo = "MainA"; break;

        case RIG_VFO_MAIN_B: myvfo = "MainB"; break;

        case RIG_VFO_SUB: myvfo = "Sub"; break;

        case RIG_VFO_SUB_A: myvfo = "SubA"; break;

        case RIG_VFO_SUB_B: myvfo = "SubB"; break;

        case RIG_VFO_MEM: myvfo = "MEM"; break;

        default: myvfo = "VFOA";
        }

        SNPRINTF(vfostr, len, " %s", myvfo);
    }

    return RIG_OK;
}

static int netrigctl_init(RIG *rig)
{
    // cppcheck says leak here but it's freed in cleanup
    struct netrigctl_priv_data *priv;

    if (!rig || !rig->caps)
    {
        return -RIG_EINVAL;
    }

    STATE(rig)->priv = (struct netrigctl_priv_data *)calloc(1, sizeof(
                           struct netrigctl_priv_data));

    if (!STATE(rig)->priv)
    {
        return -RIG_ENOMEM;
    }

    priv = STATE(rig)->priv;
    memset(priv, 0, sizeof(struct netrigctl_priv_data));

    rig_debug(RIG_DEBUG_TRACE, "%s version %s\n", __func__, rig->caps->version);

    /*
     * set arbitrary initial status
     * VFO will be updated in open call
     */
    priv->vfo_curr = RIG_VFO_A;
    priv->rigctld_vfo_mode = 0;
    netrigctl_reset_drain_state(priv);

    priv->model_caps = rig->caps;
    priv->caps = *rig->caps;
    rig->caps = &priv->caps;
    RIGPORT(rig)->rig = rig;
    rig_set_raw_hooks(rig, netrigctl_raw_prepare, NULL);
    rig_set_network_flush_hook(rig, netrigctl_network_flush_prepare);

    return RIG_OK;
}

static int netrigctl_cleanup(RIG *rig)
{
    struct netrigctl_priv_data *priv = STATE(rig)->priv;

    rig_set_raw_hooks(rig, NULL, NULL);
    rig_set_network_flush_hook(rig, NULL);

    if (priv)
    {
        for (int idx = 0; idx < RIG_SETTING_MAX; idx++)
        {
            netrigctl_forget_parm_string(rig, idx);
        }

        rig->caps = priv->model_caps;
        free(priv);
    }

    STATE(rig)->priv = NULL;
    return RIG_OK;
}

int parse_array_int(const char *s, const char *delim, int *array, int array_len)
{
    char *p;
    char *dup = strdup(s);
    char *rest = dup;
    int n = 0;

    if (dup == NULL)
    {
        return -1;
    }

    while (n < array_len && (p = strtok_r(rest, delim, &rest)))
    {
        array[n] = atoi(p);
        ++n;
    }

    free(dup);
    return n;
}

int parse_array_double(const char *s, const char *delim, double *array,
                       int array_len)
{
    return dummy_parse_rigctl_double_list(s, delim, array, array_len);
}



static void sync_setting_masks(RIG *rig)
{
    struct rig_state *rs = STATE(rig);

    rs->has_get_func = rig->caps->has_get_func;
    rs->has_set_func = rig->caps->has_set_func;
    rs->has_get_level = rig->caps->has_get_level;
    rs->has_set_level = rig->caps->has_set_level;
    rs->has_get_parm = rig->caps->has_get_parm;
    rs->has_set_parm = rig->caps->has_set_parm;
}

static int read_setting_masks(RIG *rig)
{
    setting_t masks[6];

    for (size_t i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i)
    {
        char line[BUF_MAX];
        int len = read_string(RIGPORT(rig), (unsigned char *)line,
                              sizeof(line), "\n", 1, 0, 1);

        if (len < 0)
        {
            return len;
        }

        const char *start = line + strspn(line, " \t");

        if (*start < '0' || *start > '9')
        {
            return -RIG_EPROTO;
        }

        char *end;
        errno = 0;
        unsigned long long mask = strtoull(start, &end, 0);

        if (errno == ERANGE || mask > UINT64_MAX || end == start)
        {
            return -RIG_EPROTO;
        }

        end += strspn(end, " \t\r");

        if (*end != '\n' || end + 1 != line + len)
        {
            return -RIG_EPROTO;
        }

        masks[i] = mask;
    }

    rig->caps->has_get_func = masks[0];
    rig->caps->has_set_func = masks[1];
    rig->caps->has_get_level = masks[2];
    rig->caps->has_set_level = masks[3];
    rig->caps->has_get_parm = masks[4];
    rig->caps->has_set_parm = masks[5];
    sync_setting_masks(rig);
    return RIG_OK;
}

static int netrigctl_open(RIG *rig)
{
    int ret, i;
    struct rig_state *rs = STATE(rig);
    hamlib_port_t *rp = RIGPORT(rig);
    int prot_ver;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct netrigctl_priv_data *priv;


    ENTERFUNC;

    priv = (struct netrigctl_priv_data *)STATE(rig)->priv;
    priv->rx_vfo = RIG_VFO_A;
    priv->tx_vfo = RIG_VFO_B;
    netrigctl_reset_drain_state(priv);
    priv->has_get_position = 0;
    /* Start from the model's caps: dump_state below takes out what the
     * server lacks, and a reopen must not keep what an earlier server
     * took out. */
    for (i = 0; i < RIG_SETTING_MAX; i++)
    {
        netrigctl_forget_parm_string(rig, i);
    }

    priv->caps = *priv->model_caps;
    sync_setting_masks(rig);
    rs->vfo_ops = priv->caps.vfo_ops;
    rs->ctcss_list = priv->caps.ctcss_list;
    rs->dcs_list = priv->caps.dcs_list;

    SNPRINTF(cmd, sizeof(cmd), "\\chk_vfo\n");
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (sscanf(buf, "%d", &priv->rigctld_vfo_mode) == 1)
    {
        STATE(rig)->vfo_opt = priv->rigctld_vfo_mode;
        rig_debug(RIG_DEBUG_TRACE, "%s: chkvfo=%d\n", __func__, priv->rigctld_vfo_mode);
    }
    else if (ret == 2)
    {
        if (buf[0]) { sscanf(buf, "%d", &priv->rigctld_vfo_mode); }
    }
    else if (ret < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: chk_vfo error: %s\n", __func__,
                  rigerror(ret));
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s:  unknown value returned from netrigctl_transaction=%d\n",
                  __func__, ret);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo_mode=%d\n", __func__,
              priv->rigctld_vfo_mode);

    SNPRINTF(cmd, sizeof(cmd), "\\dump_state\n");

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    prot_ver = atoi(buf);
#define RIGCTLD_PROT_VER 0

    if (prot_ver < RIGCTLD_PROT_VER)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rs->deprecated_itu_region = atoi(buf);

    for (i = 0; i < HAMLIB_FRQRANGESIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = dummy_parse_rigctl_range(buf, &rs->rx_range_list[i]);

        if (ret != RIG_OK)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_FRNG_END(rs->rx_range_list[i]))
        {
            break;
        }
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = dummy_parse_rigctl_range(buf, &rs->tx_range_list[i]);

        if (ret != RIG_OK)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_FRNG_END(rs->tx_range_list[i]))
        {
            break;
        }

        switch (i)
        {
        }

        rig->caps->tx_range_list1->startf = rs->tx_range_list[i].startf;
        rig->caps->tx_range_list1->endf = rs->tx_range_list[i].endf;
        rig->caps->tx_range_list1->modes = rs->tx_range_list[i].modes;
        rig->caps->tx_range_list1->low_power = rs->tx_range_list[i].low_power;
        rig->caps->tx_range_list1->high_power = rs->tx_range_list[i].high_power;
        rig->caps->tx_range_list1->vfo = rs->tx_range_list[i].vfo;
        rig->caps->tx_range_list1->ant = rs->tx_range_list[i].ant;
    }

    for (i = 0; i < HAMLIB_TSLSTSIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = sscanf(buf, "%"SCNXll"%ld",
                     &rs->tuning_steps[i].modes,
                     &rs->tuning_steps[i].ts);

        if (ret != 2)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_TS_END(rs->tuning_steps[i]))
        {
            break;
        }
    }

    for (i = 0; i < HAMLIB_FLTLSTSIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = sscanf(buf, "%"SCNXll"%ld",
                     &rs->filters[i].modes,
                     &rs->filters[i].width);

        if (ret != 2)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_FLT_END(rs->filters[i]))
        {
            break;
        }
    }

#if 0
    /* TODO */
    chan_t chan_list[HAMLIB_CHANLSTSIZ]; /*!< Channel list, zero ended */
#endif

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_rit = rs->max_rit = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_xit = rs->max_xit = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_ifshift = rs->max_ifshift = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rs->announces = atoi(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = sscanf(buf, "%d%d%d%d%d%d%d",
                 &rs->preamp[0], &rs->preamp[1],
                 &rs->preamp[2], &rs->preamp[3],
                 &rs->preamp[4], &rs->preamp[5],
                 &rs->preamp[6]);
    rig->caps->preamp[0] = rs->preamp[0];
    rig->caps->preamp[1] = rs->preamp[1];
    rig->caps->preamp[2] = rs->preamp[2];
    rig->caps->preamp[3] = rs->preamp[3];
    rig->caps->preamp[4] = rs->preamp[4];
    rig->caps->preamp[5] = rs->preamp[5];
    rig->caps->preamp[6] = rs->preamp[6];

    if (ret < 0 || ret >= HAMLIB_MAXDBLSTSIZ)
    {
        ret = 0;
    }

    rig->caps->preamp[ret] = rs->preamp[ret] = RIG_DBLST_END;

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = sscanf(buf, "%d%d%d%d%d%d%d",
                 &rs->attenuator[0], &rs->attenuator[1],
                 &rs->attenuator[2], &rs->attenuator[3],
                 &rs->attenuator[4], &rs->attenuator[5],
                 &rs->attenuator[6]);
    rig->caps->attenuator[0] = rs->attenuator[0];
    rig->caps->attenuator[1] = rs->attenuator[1];
    rig->caps->attenuator[2] = rs->attenuator[2];
    rig->caps->attenuator[3] = rs->attenuator[3];
    rig->caps->attenuator[4] = rs->attenuator[4];
    rig->caps->attenuator[5] = rs->attenuator[5];
    rig->caps->attenuator[6] = rs->attenuator[6];

    if (ret < 0 || ret >= HAMLIB_MAXDBLSTSIZ)
    {
        ret = 0;
    }

    rig->caps->attenuator[ret] = rs->attenuator[ret] = RIG_DBLST_END;

    ret = read_setting_masks(rig);

    if (ret != RIG_OK)
    {
        RETURNFUNC(ret);
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->rx_range_list[i]); i++)
    {
        rs->mode_list |= rs->rx_range_list[i].modes;
        rs->vfo_list |= rs->rx_range_list[i].vfo;
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->tx_range_list[i]); i++)
    {
        rs->mode_list |= rs->tx_range_list[i].modes;
        rs->vfo_list |= rs->tx_range_list[i].vfo;
    }

    if (rs->vfo_list == 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo_list empty, defaulting to A/B\n",
                  __func__);
        rs->vfo_list = RIG_VFO_A | RIG_VFO_B;
    }

    dummy_reset_agc_levels(rig->caps->agc_levels,
                           &rig->caps->agc_level_count);
    dummy_reset_agc_levels(rs->agc_levels, &rs->agc_level_count);

    if (prot_ver == 0) { RETURNFUNC(RIG_OK); }

    // otherwise we continue reading protocol 1 fields


    do
    {
        char line_buf[4096];
        char setting[32], value[4096];
        hamlib_port_t *pttp = PTTPORT(rig);
        ret = read_string(rp, (unsigned char *) line_buf, sizeof(line_buf), "\n", 1, 0,
                          1);
        strtok(line_buf, "\r\n"); // chop the EOL

        rig_debug(RIG_DEBUG_VERBOSE, "## %s\n", line_buf);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        if (strncmp(line_buf, "done", 4) == 0) { break; }

        if (sscanf(line_buf, "%31[^=]=%4095[^\t\n]", setting, value) == 2)
        {
            if (strcmp(setting, "vfo_ops") == 0)
            {
                rig->caps->vfo_ops = STATE(rig)->vfo_ops = strtoll(value, NULL, 0);
                rig_debug(RIG_DEBUG_TRACE, "%s: %s set to %d\n", __func__, setting,
                          rig->caps->vfo_ops);
            }
            else if (strcmp(setting, "ptt_type") == 0)
            {
                ptt_type_t temp = (ptt_type_t)strtol(value, NULL, 0);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt_type='%s'(%d)\n", __func__, value, temp);

                if (RIG_PTT_RIG_MICDATA == pttp->type.ptt
                        || temp == RIG_PTT_RIG_MICDATA)
                {
                    /*
                     * remote PTT must always be RIG_PTT_RIG_MICDATA
                     * if there is any PTT capability and we have not
                     * locally overridden it
                     */
                    pttp->type.ptt = RIG_PTT_RIG_MICDATA;
                    rig->caps->ptt_type = STATE(rig)->ptt_type = RIG_PTT_RIG_MICDATA;
                    rig_debug(RIG_DEBUG_TRACE, "%s: %s set to %d\n", __func__, setting,
                              pttp->type.ptt);
                }
                else
                {
                    rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt_type= %d\n", __func__, temp);
                    pttp->type.ptt = temp;
                    rig->caps->ptt_type = STATE(rig)->ptt_type = temp;
                }
            }

            else if (strcmp(setting, "targetable_vfo") == 0)
            {
                rig->caps->targetable_vfo = STATE(rig)->targetable_vfo = strtol(value, NULL, 0);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: targetable_vfo=0x%2x\n", __func__,
                          rig->caps->targetable_vfo);
            }

            else if (strcmp(setting, "has_set_vfo") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_vfo = NULL; }
            }
            else if (strcmp(setting, "has_get_vfo") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_vfo = NULL; }
            }
            else if (strcmp(setting, "has_set_freq") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_freq = NULL; }
            }
            else if (strcmp(setting, "has_get_freq") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_freq = NULL; }
            }
            else if (strcmp(setting, "has_set_conf") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_conf = NULL; }
            }
            else if (strcmp(setting, "has_get_conf") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_conf = NULL; }
            }
            else if (strcmp(setting, "has_get_position") == 0)
            {
                priv->has_get_position = strtol(value, NULL, 0) != 0;
            }
            else if (strcmp(setting, "has_get_ant") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_ant = NULL; }
            }
            else if (strcmp(setting, "has_set_ant") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_ant = NULL; }
            }

#if 0 // for the future
            else if (strcmp(setting, "has_set_trn") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_trn = NULL; }
            }
            else if (strcmp(setting, "has_get_trn") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_trn = NULL; }
            }

#endif
            else if (strcmp(setting, "has_power2mW") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->power2mW = NULL; }
            }
            else if (strcmp(setting, "has_mW2power") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->mW2power = NULL; }
            }
            else if (strcmp(setting, "timeout") == 0)
            {
                // use the rig's timeout value plus 500ms for potential network delays
                rig->caps->timeout = strtol(value, NULL, 0) + 500;
                rig_debug(RIG_DEBUG_TRACE, "%s: timeout value = '%s', final timeout=%d\n",
                          __func__, value, rig->caps->timeout);
            }
            else if (strcmp(setting, "rig_model") == 0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: rig_model=%s\n", __func__, value);
            }
            else if (strcmp(setting, "rigctld_version") == 0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: rigctld_version=%s\n", __func__, value);
            }
            else if (strcmp(setting, "ctcss_list") == 0)
            {
                int n;
                double ctcss[CTCSS_LIST_SIZE];

                n = parse_array_double(value, " \n\r", ctcss, CTCSS_LIST_SIZE);

                if (n < 0)
                {
                    RETURNFUNC(-RIG_EPROTO);
                }

                for (i = 0; i < n && ctcss[i] != 0; ++i) { priv->ctcss_list[i] = ctcss[i] * 10; }

                priv->ctcss_list[i] = 0;
                priv->caps.ctcss_list = priv->ctcss_list;
                rs->ctcss_list = priv->ctcss_list;
            }
            else if (strcmp(setting, "dcs_list") == 0)
            {
                int n;
                int dcs[DCS_LIST_SIZE];

                n = parse_array_int(value, " \n\r", dcs, DCS_LIST_SIZE);

                if (n < 0)
                {
                    RETURNFUNC(-RIG_EPROTO);
                }

                for (i = 0; i < n && dcs[i] != 0; i++) { priv->dcs_list[i] = dcs[i]; }

                priv->dcs_list[i] = 0;
                priv->caps.dcs_list = priv->dcs_list;
                rs->dcs_list = priv->dcs_list;
            }
            else if (strcmp(setting, "agc_levels") == 0)
            {
                enum agc_level_e agc_levels[HAMLIB_MAX_AGC_LEVELS];
                int agc_level_count;

                ret = dummy_parse_agc_levels(value, agc_levels, &agc_level_count);

                if (ret != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring invalid agc_levels field '%s'\n",
                              __func__, line_buf);
                    dummy_reset_agc_levels(rig->caps->agc_levels,
                                           &rig->caps->agc_level_count);
                    dummy_reset_agc_levels(rs->agc_levels,
                                           &rs->agc_level_count);
                    continue;
                }

                memcpy(rig->caps->agc_levels, agc_levels, sizeof(agc_levels));
                memcpy(rs->agc_levels, agc_levels, sizeof(agc_levels));
                rig->caps->agc_level_count = rs->agc_level_count = agc_level_count;
            }
            else if (strcmp(setting, "level_gran") == 0)
            {
                char *p = strtok(value, ";");

                for (i = 0; p != NULL && i < RIG_SETTING_MAX; ++i)
                {
                    gran_t parsed;
                    int idx;
                    setting_t level;

                    if (sscanf(p, "%d", &idx) != 1 || idx < 0
                            || idx >= RIG_SETTING_MAX)
                    {
                        RETURNFUNC(-RIG_EPROTO);
                    }

                    level = rig_idx2setting(idx);

                    if (RIG_LEVEL_IS_FLOAT(level))
                    {
                        if (dummy_parse_rigctl_gran(p, 1, &idx, &parsed) != RIG_OK)
                        {
                            RETURNFUNC(-RIG_EPROTO);
                        }
                    }
                    else
                    {
                        if (dummy_parse_rigctl_gran(p, 0, &idx, &parsed) != RIG_OK)
                        {
                            RETURNFUNC(-RIG_EPROTO);
                        }
                    }

                    rig->caps->level_gran[idx] = rs->level_gran[idx] = parsed;

                    p = strtok(NULL, ";");
                }
            }
            else if (strcmp(setting, "parm_gran") == 0)
            {
                char *p = strtok(value, ";");

                for (i = 0; p != NULL && i < RIG_SETTING_MAX; ++i)
                {
                    char *equals;
                    char *index_end;
                    long parsed_index;
                    int idx, level;
                    gran_t parsed;

                    errno = 0;
                    parsed_index = strtol(p, &index_end, 10);
                    equals = strchr(p, '=');

                    if (errno == ERANGE || equals == NULL || equals == p
                            || index_end != equals || equals[1] == '\0'
                            || strchr(equals + 1, '=') != NULL
                            || parsed_index < 0 || parsed_index >= RIG_SETTING_MAX)
                    {
                        RETURNFUNC(-RIG_EPROTO);
                    }

                    idx = (int)parsed_index;
                    level = rig_idx2setting(idx);

                    netrigctl_forget_parm_string(rig, idx);
                    rig->caps->parm_gran[idx].step.s = 0;

                    if (RIG_PARM_IS_FLOAT(level))
                    {
                        if (dummy_parse_rigctl_gran(p, 1, &idx, &parsed) != RIG_OK)
                        {
                            RETURNFUNC(-RIG_EPROTO);
                        }

                        rig->caps->parm_gran[idx] = rs->parm_gran[idx] = parsed;
                    }
                    else if (RIG_PARM_IS_STRING(level))
                    {
                        char *string_value = strdup(equals + 1);

                        if (string_value == NULL)
                        {
                            RETURNFUNC(-RIG_ENOMEM);
                        }

                        priv->parm_strings[idx] = string_value;
                        rig->caps->parm_gran[idx].step.s = string_value;
                        rs->parm_gran[idx].step.s = string_value;
                    }
                    else // must be INT
                    {
                        if (dummy_parse_rigctl_gran(p, 0, &idx, &parsed) != RIG_OK)
                        {
                            RETURNFUNC(-RIG_EPROTO);
                        }

                        rig->caps->parm_gran[idx] = rs->parm_gran[idx] = parsed;
                    }

                    p = strtok(NULL, ";");
                }
            }
            else if (strcmp(setting, "hamlib_version") == 0)
            {
                //printf("rigctld: %s\n", value);
            }


            else
            {
                // not an error -- just a warning for backward compatibility
                rig_debug(RIG_DEBUG_ERR, "%s: unknown setting='%s'\n", __func__, line_buf);
            }
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: invalid dumpcaps line, expected 'setting=value', got '%s'\n", __func__,
                      line_buf);
        }


    }
    while (1);

    /* Query streaming capabilities from rigctld.
     * Streaming commands require '+' ext_resp prefix.
     * Gracefully skip if rigctld doesn't support streaming. */
    {
        char cmd[CMD_MAX];
        int caps_count = 0;
        /* This connection's advertisement, published as SESSION caps: the
         * caps depend on the server this rig is connected to, and the
         * model's rig_caps is shared by every netrigctl rig in the process
         * — never written (backend guide, "Capabilities that depend on the
         * connection").
         * Entries are copied by stream_set_session_caps, so the parse
         * buffer lives on the stack. */
        struct rig_stream_caps netrigctl_stream_caps[HAMLIB_MAX_STREAM_CAPS];

        SNPRINTF(cmd, sizeof(cmd), "+\\stream_caps\n");
        ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

        if (ret > 0 && strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) != 0)
        {
            /* First line is a caps line, not an RPRT error */
            memset(netrigctl_stream_caps, 0, sizeof(netrigctl_stream_caps));

            char *saveptr = NULL;

            do
            {
                strtok_r(buf, "\r\n", &saveptr);

                if (strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0)
                {
                    break;
                }

                if (caps_count < HAMLIB_MAX_STREAM_CAPS && strncmp(buf, "stream_caps:", 12) != 0)
                {
                    struct rig_stream_caps sc;

                    if (rig_stream_net_parse_caps_line(buf, &sc) == 0)
                    {
                        netrigctl_stream_caps[caps_count++] = sc;
                    }
                }

                ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

                if (ret <= 0)
                {
                    break;
                }
            }
            while (1);

            ret = stream_set_session_caps(rig, netrigctl_stream_caps,
                                          caps_count);

            if (ret != RIG_OK)
            {
                rig_debug(RIG_DEBUG_WARN,
                          "%s: publishing session stream caps failed: %s\n",
                          __func__, rigerror(ret));
            }
        }
        else
        {
            /* No streaming on this server: clear any session caps left from
             * a previous connection of this rig. */
            stream_set_session_caps(rig, NULL, 0);
        }

        rig_debug(RIG_DEBUG_VERBOSE, "%s: discovered %d stream caps\n",
                  __func__, caps_count);
    }

    if (rs->auto_power_on)
    {
        rig_set_powerstat(rig, 1);
    }

    RETURNFUNC(RIG_OK);
}

static int netrigctl_close(RIG *rig)
{
    const struct rig_state *rs = STATE(rig);
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;
    int ret;
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    /* The session caps described the connection being torn down. */
    stream_set_session_caps(rig, NULL, 0);

    rig_lock(rig, 1);

    /* Do not block teardown waiting on an already stalled or desynchronized
     * control socket, except for the remaining drain window when auto_power_off
     * is requested. */
    if (priv && (priv->control_desync_err != RIG_OK
                 || priv->pending_drain_phase != NETRIGCTL_DRAIN_IDLE))
    {
        int skip_wire = (priv->control_desync_err != RIG_OK);
        int skip_err = priv->control_desync_err;

        if (!skip_wire)
        {
            int ignored_status = RIG_OK;
            int64_t close_deadline = netrigctl_reclaim_deadline_locked(rig, priv, 1);
            int step_ret = netrigctl_step_pending_drain_locked(rig,
                close_deadline, 0,
                &ignored_status);

            if (step_ret != RIG_OK)
            {
                skip_wire = 1;
                skip_err = step_ret;
            }
        }

        if (skip_wire)
        {
            rig_debug(RIG_DEBUG_WARN,
                      "%s: skipping %squit on %s control socket (%s)\n",
                      __func__,
                      (rs->auto_power_off && rs->comm_state)
                      ? "auto_power_off and " : "",
                      priv->control_desync_err != RIG_OK
                      ? "desynchronized" : "stalled",
                      rigerror2(skip_err));
            netrigctl_reset_drain_state(priv);
            rig_lock(rig, 0);
            return RIG_OK;
        }
    }

    if (rs->auto_power_off && rs->comm_state)
    {
        rig_set_powerstat(rig, 0);
    }

    ret = netrigctl_transaction(rig, "q\n", 2, buf);
    netrigctl_reset_drain_state(priv);
    rig_lock(rig, 0);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: close error %s\n", __func__, rigerror(ret));
        return ret;
    }

    rig_debug(RIG_DEBUG_ERR, "%s: done\n", __func__);
    usleep(10 * 1000);

    return RIG_OK;
}

static int netrigctl_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    int ret;
    char cmd[CMD_MAX];
    char fstr[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

#if 1 // implement set_freq VFO later if it can be detected
    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    ret = rigctl_format_decimal(fstr, sizeof(fstr), "%"FREQFMT, freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "F%s %s\n", vfostr, fstr);
#else
    ret = rigctl_format_decimal(fstr, sizeof(fstr), "%"FREQFMT, freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "F %s\n", fstr);
#endif

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);
    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s\n", __func__, strtok(cmd, "\r\n"));

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
#if 0 // disable until we figure out if we can do this without breaking backwards compatibility
    char vfotmp[16];
#endif

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__,
              rig_strvfo(vfo));

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "f%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s, reply=%s\n", __func__, strtok(cmd,
              "\r\n"), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (rigctl_parse_double(buf, RIGCTL_DECIMAL_DOT_ONLY, freq) != RIG_OK)
    {
        return -RIG_EPROTO;
    }

#if 0 // implement set_freq VFO later if it can be detected
    ret = read_string(RIGPORT(rig), buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *vfotmp = rig_parse_vfo(buf);
#endif

    return RIG_OK;
}


static int netrigctl_set_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                              pbwidth_t width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__, rig_strvfo(vfo));

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "M%s %s %li\n",
             vfostr, rig_strrmode(mode), width);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                              pbwidth_t *width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__, rig_strvfo(vfo));

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "m%s\n", vfostr);

    rig_lock(rig, 1);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *mode = rig_parse_mode(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);
    rig_lock(rig, 0);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *width = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_vfo(RIG *rig, vfo_t vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct netrigctl_priv_data *priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    priv = (struct netrigctl_priv_data *)STATE(rig)->priv;

    SNPRINTF(cmd, sizeof(cmd), "V %s\n", rig_strvfo(vfo));
    rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd='%s'\n", __func__, cmd);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }

    priv->vfo_curr = vfo; // remember our vfo
    rig_set_current_vfo_state(rig, vfo);
    return ret;
}


static int netrigctl_get_vfo(RIG *rig, vfo_t *vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct netrigctl_priv_data *priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    priv = (struct netrigctl_priv_data *)STATE(rig)->priv;

    SNPRINTF(cmd, sizeof(cmd), "v\n");

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret == -RIG_ENAVAIL || ret == -RIG_ENIMPL)
    {
        // for rigs without get_vfo we'll use our saved vfo
        *vfo = priv->vfo_curr;
        return RIG_OK;
    }

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *vfo = rig_parse_vfo(buf);

    priv->vfo_curr = *vfo;

    return RIG_OK;
}


static int netrigctl_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
    hamlib_port_t *pttp = PTTPORT(rig);

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, ptt=%d, ptt_type=%d\n",
              __func__,
              rig_strvfo(vfo), ptt, pttp->type.ptt);

    if (pttp->type.ptt == RIG_PTT_NONE) { return RIG_OK; }

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "T%s %d\n", vfostr, ptt);

    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s", __func__, cmd);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "t%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ptt = atoi(buf);

    return RIG_OK;
}

static int netrigctl_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_dcd%s\n", vfostr);  /* FIXME */

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *dcd = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_rptr_shift(RIG *rig, vfo_t vfo,
                                    rptr_shift_t rptr_shift)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "R%s %s\n", vfostr, rig_strptrshift(rptr_shift));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_rptr_shift(RIG *rig, vfo_t vfo,
                                    rptr_shift_t *rptr_shift)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "r%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *rptr_shift = rig_parse_rptr_shift(buf);

    return RIG_OK;
}


static int netrigctl_set_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t rptr_offs)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "O%s %ld\n", vfostr, rptr_offs);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t *rptr_offs)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "o%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *rptr_offs = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_ctcss_tone(RIG *rig, vfo_t vfo, tone_t tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "C%s %u\n", vfostr, tone);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_ctcss_tone(RIG *rig, vfo_t vfo, tone_t *tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "c%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tone = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_dcs_code(RIG *rig, vfo_t vfo, tone_t code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "D%s %u\n", vfostr, code);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_dcs_code(RIG *rig, vfo_t vfo, tone_t *code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "d%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *code = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_ctcss_sql(RIG *rig, vfo_t vfo, tone_t tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\set_ctcss_sql%s %u\n", vfostr, tone);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_ctcss_sql(RIG *rig, vfo_t vfo, tone_t *tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_ctcss_sql%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tone = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_dcs_sql(RIG *rig, vfo_t vfo, unsigned int code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\set_dcs_sql%s %u\n", vfostr, code);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_get_dcs_sql(RIG *rig, vfo_t vfo, unsigned int *code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_dcs_sql%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *code = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_split_freq(RIG *rig, vfo_t vfo, freq_t tx_freq)
{
    int ret;
    char cmd[CMD_MAX];
    char fstr[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    ret = rigctl_format_decimal(fstr, sizeof(fstr), "%"FREQFMT,
                                          tx_freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "I%s %s\n", vfostr, fstr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_split_freq(RIG *rig, vfo_t vfo, freq_t *tx_freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "i%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (rigctl_parse_double(buf, RIGCTL_DECIMAL_DOT_ONLY, tx_freq) != RIG_OK)
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int netrigctl_set_split_mode(RIG *rig, vfo_t vfo, rmode_t tx_mode,
                                    pbwidth_t tx_width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "X%s %s %li\n",
             vfostr, rig_strrmode(tx_mode), tx_width);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                                    pbwidth_t *tx_width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "x%s\n", vfostr);

    rig_lock(rig, 1);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *tx_mode = rig_parse_mode(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);
    rig_lock(rig, 0);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tx_width = atoi(buf);

    return RIG_OK;
}

static int netrigctl_set_split_vfo(RIG *rig, vfo_t vfo, split_t split,
                                   vfo_t tx_vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, vfotx=%s, split=%d\n", __func__,
              rig_strvfo(vfo), rig_strvfo(tx_vfo), split);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "S%s %d %s\n", vfostr, split, rig_strvfo(tx_vfo));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split,
                                   vfo_t *tx_vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "s%s\n", vfostr);

    rig_lock(rig, 1);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *split = atoi(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);
    rig_lock(rig, 0);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }


    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *tx_vfo = rig_parse_vfo(buf);

    return RIG_OK;
}

static int netrigctl_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "J%s %ld\n", vfostr, rit);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_rit(RIG *rig, vfo_t vfo, shortfreq_t *rit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "j%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *rit = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_xit(RIG *rig, vfo_t vfo, shortfreq_t xit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "Z%s %ld\n", vfostr, xit);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_xit(RIG *rig, vfo_t vfo, shortfreq_t *xit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "z%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *xit = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_ts(RIG *rig, vfo_t vfo, shortfreq_t ts)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "N%s %ld\n", vfostr, ts);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_ts(RIG *rig, vfo_t vfo, shortfreq_t *ts)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "n%s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ts = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "U%s %s %i\n", vfostr, rig_strfunc(func), status);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    if (strlen(rig_strfunc(func)) == 0) { return -RIG_ENAVAIL; }

    SNPRINTF(cmd, sizeof(cmd), "u%s %s\n", vfostr, rig_strfunc(func));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *status = atoi(buf);

    return RIG_OK;
}


static int netrigctl_set_level(RIG *rig, vfo_t vfo, setting_t level,
                               value_t val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char lstr[32];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        ret = rigctl_format_decimal(lstr, sizeof(lstr), "%f", val.f);

        if (ret != RIG_OK) { return ret; }
    }
    else
    {
        SNPRINTF(lstr, sizeof(lstr), "%d", val.i);
    }

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "L%s %s %s\n", vfostr, rig_strlevel(level),
             lstr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }

}


static int netrigctl_get_level(RIG *rig, vfo_t vfo, setting_t level,
                               value_t *val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "l%s %s\n", vfostr, rig_strlevel(level));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        if (rigctl_parse_float(buf, RIGCTL_DECIMAL_DOT_ONLY, &val->f) != RIG_OK)
        {
            return -RIG_EPROTO;
        }
    }
    else
    {
        val->i = atoi(buf);
    }

    return RIG_OK;
}


static int netrigctl_set_powerstat(RIG *rig, powerstat_t status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\set_powerstat %d\n", status);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_powerstat(RIG *rig, powerstat_t *status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    rig_lock(rig, 1);
    ret = netrigctl_reclaim_pending_drain_locked(rig, 1);

    if (ret != RIG_OK)
    {
        rig_lock(rig, 0);
        return ret;
    }

    SNPRINTF(cmd, sizeof(cmd), "\\get_powerstat\n");

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);
    rig_lock(rig, 0);

    if (ret > 0)
    {
        int offset = 0;

        // see if there is a RPRT answer to make SDR++ happy
        if (strstr(buf, "RPRT")) { offset = 4; }

        *status = atoi(&buf[offset]);
    }
    else
    {
        // was causing problems with sdr++ since it does not have PS command
        // a return of 1 should indicate there is no powerstat command available
        // so we fake the ON status
        // also a problem with Flex 6xxx and Log4OM not working due to lack of PS command
        if (ret != -RIG_ETIMEOUT)
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: PS command failed (ret=%d) so returning RIG_POWER_ON\n", __func__, ret);
            *status = RIG_POWER_ON;
        }
        else
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: PS command failed (ret=%d) so returning RIG_POWER_OFF\n", __func__, ret);
            *status = RIG_POWER_OFF;
        }
    }

    return RIG_OK; // always return RIG_OK
}


int netrigctl_format_parm_command(char *cmd, size_t cmd_size,
                                  setting_t parm, value_t val)
{
    const char *parm_name;
    int len;

    if (cmd == NULL || cmd_size == 0)
    {
        return -RIG_EINVAL;
    }

    cmd[0] = '\0';
    parm_name = rig_strparm(parm);

    if (parm_name[0] == '\0')
    {
        return -RIG_EINVAL;
    }

    if (RIG_PARM_IS_FLOAT(parm))
    {
        char pstr[32];
        int ret = rigctl_format_decimal(pstr, sizeof(pstr), "%f", val.f);

        if (ret != RIG_OK)
        {
            return ret;
        }

        len = snprintf(cmd, cmd_size, "P %s %s\n", parm_name, pstr);
    }
    else if (RIG_PARM_IS_STRING(parm))
    {
        if (val.cs == NULL || val.cs[0] == '\0'
                || strpbrk(val.cs, "\r\n") != NULL)
        {
            return -RIG_EINVAL;
        }

        len = snprintf(cmd, cmd_size, "P %s %s\n", parm_name, val.cs);
    }
    else
    {
        len = snprintf(cmd, cmd_size, "P %s %d\n", parm_name, val.i);
    }

    if (len < 0)
    {
        cmd[0] = '\0';
        return -RIG_EINVAL;
    }

    if ((size_t)len >= cmd_size)
    {
        cmd[0] = '\0';
        return -RIG_ETRUNC;
    }

    return len;
}


static int netrigctl_set_parm(RIG *rig, setting_t parm, value_t val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_format_parm_command(cmd, sizeof(cmd), parm, val);

    if (ret < 0)
    {
        return ret;
    }

    ret = netrigctl_transaction(rig, cmd, ret, buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


int netrigctl_decode_parm_response(setting_t parm, value_t *val,
                                   const char *response, size_t response_len,
                                   char *string_value,
                                   size_t string_value_size)
{
    const char *source = response;
    size_t source_len;

    if (val == NULL || response == NULL || response_len == 0
            || response[response_len - 1] != '\n')
    {
        return -RIG_EPROTO;
    }

    source_len = response_len - 1;

    if (source_len > 0 && response[source_len - 1] == '\r')
    {
        source_len--;
    }

    if (source_len == 0 || memchr(response, '\0', source_len) != NULL
            || memchr(response, '\r', source_len) != NULL
            || memchr(response, '\n', source_len) != NULL)
    {
        return -RIG_EPROTO;
    }

    if (RIG_PARM_IS_FLOAT(parm))
    {
        if (rigctl_parse_float(response, RIGCTL_DECIMAL_DOT_ONLY,
                               &val->f) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        return RIG_OK;
    }

    if (!RIG_PARM_IS_STRING(parm))
    {
        val->i = atoi(response);
        return RIG_OK;
    }

    if (string_value == NULL || string_value_size == 0)
    {
        return -RIG_EINVAL;
    }

    if (parm == RIG_PARM_KEYERTYPE)
    {
        static const struct
        {
            const char *name;
            const char *value;
        } keyertype_values[] = {
            { "STRAIGHT", "0" },
            { "BUG", "1" },
            { "PADDLE", "2" },
            { "UNKNOWN", "4" },
        };

        for (size_t i = 0;
                i < sizeof(keyertype_values) / sizeof(keyertype_values[0]); i++)
        {
            if (strlen(keyertype_values[i].name) == source_len
                    && memcmp(source, keyertype_values[i].name, source_len) == 0)
            {
                source = keyertype_values[i].value;
                source_len = strlen(source);
                break;
            }
        }
    }

    if (source_len >= string_value_size)
    {
        return -RIG_ETRUNC;
    }

    memcpy(string_value, source, source_len);
    string_value[source_len] = '\0';
    val->cs = string_value;

    return RIG_OK;
}


static int netrigctl_get_parm(RIG *rig, setting_t parm, value_t *val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "p %s\n", rig_strparm(parm));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (ret == sizeof(buf) - 1 && buf[ret - 1] != '\n')
    {
        return -RIG_ETRUNC;
    }

    return netrigctl_decode_parm_response(parm, val, buf, ret,
                                          priv->parm_value,
                                          sizeof(priv->parm_value));
}


static int netrigctl_set_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t option)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
    int i_ant = 0;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, ant=0x%02x, option=%d\n", __func__,
              ant, option.i);

    switch (ant)
    {
    case RIG_ANT_1: i_ant = 0; break;

    case RIG_ANT_2: i_ant = 1; break;

    case RIG_ANT_3: i_ant = 2; break;

    case RIG_ANT_4: i_ant = 3; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: more than 4 antennas? ant=0x%02x\n", __func__,
                  ant);
    }

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "Y%s %d %d\n", vfostr, i_ant, option.i);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t *option,
                             ant_t *ant_curr, ant_t *ant_tx, ant_t *ant_rx)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    if (ant == RIG_ANT_CURR)
    {
        SNPRINTF(cmd, sizeof(cmd), "y%s\n", vfostr);
    }
    else
    {
        SNPRINTF(cmd, sizeof(cmd), "y%s %u\n", vfostr, ant);
    }

    rig_lock(rig, 1);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: buf='%s'\n", __func__, buf);
    ret = sscanf(buf, "%u\n", ant_curr);

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 ant integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }

    if (ant != RIG_ANT_CURR)
    {
        ret = sscanf(buf, "%d\n", &option->i);
    }

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 option integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);
    rig_lock(rig, 0);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    ret = sscanf(buf, "%d\n", &(option->i));

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 option integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }


    return RIG_OK;
}


static int netrigctl_set_bank(RIG *rig, vfo_t vfo, int bank)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "B %d\n", bank);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_set_mem(RIG *rig, vfo_t vfo, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "E%s %d\n", vfostr, ch);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int netrigctl_get_mem(RIG *rig, vfo_t vfo, int *ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "e %s\n", vfostr);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ch = atoi(buf);

    return RIG_OK;
}

static int netrigctl_scan(RIG *rig, vfo_t vfo, scan_t scan, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "g %s %d\n", rig_strscan(scan), ch);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "G%s %s\n", vfostr, rig_strvfop(op));

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_set_channel(RIG *rig, vfo_t vfo, const channel_t *chan)
{
    return -RIG_ENIMPL;
}


static int netrigctl_get_channel(RIG *rig, vfo_t vfo, channel_t *chan,
                                 int read_only)
{
    return -RIG_ENIMPL;
}


static const char *netrigctl_get_info(RIG *rig)
{
    int ret;
    char cmd[CMD_MAX];
    static char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "_\n");

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret < 0)
    {
        return NULL;
    }

    buf [ret] = '\0';

    return buf;
}



static int netrigctl_send_dtmf(RIG *rig, vfo_t vfo, const char *digits)
{
    int ret, len;
    char *cmdp;
    const char cmd[] = "\\send_dtmf ";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    // allocate memory for size of (cmd + digits + \n + \0)
    len = strlen(cmd) + strlen(digits) + 2;
    cmdp = calloc(1, len);

    if (cmdp == NULL)
    {
        return -RIG_ENOMEM;
    }

    SNPRINTF(cmdp, len, "%s%s\n", cmd, digits);

    ret = netrigctl_transaction(rig, cmdp, strlen(cmdp), buf);
    free(cmdp);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_recv_dtmf(RIG *rig, vfo_t vfo, char *digits, int *length)
{
    int ret;
    char cmd[CMD_MAX];
    static char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\recv_dtmf\n");

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (ret > *length)
    {
        ret = *length;
    }

    strncpy(digits, buf, ret);
    *length = ret;
    digits [ret] = '\0';

    return RIG_OK;
}

static int netrigctl_send_voice_mem(RIG *rig, vfo_t vfo, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\send_voice_mem %d\n", ch);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_send_morse(RIG *rig, vfo_t vfo, const char *msg)
{
    int ret, len;
    char *cmdp;
    const char cmd[] = "\\send_morse ";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    // allocate memory for size of (cmd + msg + \n + \0)
    len = strlen(cmd) + strlen(msg) + 2;
    cmdp = calloc(1, len);

    if (cmdp == NULL)
    {
        return -RIG_ENOMEM;
    }

    SNPRINTF(cmdp, len, "%s%s\n", cmd, msg);

    ret = netrigctl_transaction(rig, cmdp, strlen(cmdp), buf);
    free(cmdp);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_stop_morse(RIG *rig, vfo_t vfo)
{
    int ret;
    char cmd[] = "\\stop_morse\n";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int netrigctl_set_vfo_opt(RIG *rig, int status)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_vfo_opt %d\n", status);
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret != RIG_OK)
    {
        return (ret > 0) ? -RIG_EPROTO : ret;
    }

    STATE(rig)->vfo_opt = status;
    return RIG_OK;
}

#if 0 // for the futurem -- would have to poll to get the pushed data
static int netrigctl_set_trn(RIG *rig, int trn)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_trn %s\n", trn ? "ON" : "OFF");
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret < 0)
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}


static int netrigctl_get_trn(RIG *rig, int *trn)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    ENTERFUNC;
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\get_trn\n");
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    if (strstr(buf, "OFF")) { *trn = RIG_TRN_OFF; }
    else if (strstr(buf, "RIG")) { *trn = RIG_TRN_RIG; }
    else if (strstr(buf, "POLL")) { *trn = RIG_TRN_POLL; }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Expected OFF, RIG, or POLL, got '%s'\n", __func__,
                  buf);
        ret = -RIG_EINVAL;
    }

    RETURNFUNC(ret);
}
#endif

static int netrigctl_mW2power(RIG *rig, float *power, unsigned int mwpower,
                              freq_t freq, rmode_t mode)
{
    char cmdbuf[CMD_MAX];
    char fstr[CMD_MAX];
    char buf[BUF_MAX];
    int ret;

    ENTERFUNC;

    ret = rigctl_format_decimal(fstr, sizeof(fstr), "%.0f", freq);

    if (ret != RIG_OK) { RETURNFUNC(ret); }

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\mW2power %u %s %s\n", mwpower,
             fstr, rig_strrmode(mode));
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    if (rigctl_parse_float(buf, RIGCTL_DECIMAL_DOT_ONLY, power) != RIG_OK)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    RETURNFUNC(RIG_OK);
}


static int netrigctl_power2mW(RIG *rig, unsigned int *mwpower, float power,
                              freq_t freq, rmode_t mode)
{
    char cmdbuf[CMD_MAX];
    char fstr[CMD_MAX];
    char pstr[32];
    char buf[BUF_MAX];
    int ret;

    ENTERFUNC;

    // we shouldn't need any precision than microwatts
    ret = rigctl_format_decimal(pstr, sizeof(pstr), "%.3f", power);

    if (ret != RIG_OK) { RETURNFUNC(ret); }

    ret = rigctl_format_decimal(fstr, sizeof(fstr), "%.0f", freq);

    if (ret != RIG_OK) { RETURNFUNC(ret); }

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\power2mW %s %s %s\n", pstr, fstr,
             rig_strrmode(mode));
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    if (parse_protocol_uint(buf, mwpower) != RIG_OK)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    RETURNFUNC(RIG_OK);
}

int netrigctl_password(RIG *rig, const char *key1)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int retval;

    ENTERFUNC;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: submitting password\n", __func__);
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\password %s\n", key1);
    retval = netrigctl_transaction_internal(rig, cmdbuf, strlen(cmdbuf), buf,
                                            1);

    if (retval > RIG_OK)
    {
        retval = -RIG_EPROTO;
    }

    RETURNFUNC(retval);
}

int netrigctl_set_lock_mode(RIG *rig, int lock)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_lock_mode %d\n", lock);

    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret != RIG_OK)
    {
        return (ret > 0) ? -RIG_EPROTO : ret;
    }

    return (RIG_OK);
}

int netrigctl_get_lock_mode(RIG *rig, int *lock)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int ret;
    hamlib_port_t *rp = RIGPORT(rig);

    rig_lock(rig, 1);
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\get_lock_mode\n");
    ret = netrigctl_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    sscanf(buf, "%d", lock);
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);
    rig_lock(rig, 0);
    return (RIG_OK);
}

/* Days from 1970-01-01 to a Gregorian date (there is no timegm on Windows). */
static int64_t netrigctl_days_from_civil(int year, int month, int day)
{
    int y = month <= 2 ? year - 1 : year;
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return (int64_t) era * 146097 + doe - 719468;
}


/* The FixTime of \get_position, as in 2027-01-01T13:06:41.000Z.  Anything
 * else, and a date or time that does not exist, leaves the time unknown. */
static void netrigctl_parse_fix_time(const char *value,
                                     struct rig_position *pos)
{
    static const char form[] = "0000-00-00T00:00:00.000Z";
    static const int month_length[] =
    { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int year, month, day, hour, minute, second, millis, leap;

    if (strlen(value) != sizeof(form) - 1)
    {
        return;
    }

    for (size_t i = 0; i < sizeof(form) - 1; i++)
    {
        int digit = value[i] >= '0' && value[i] <= '9';

        if (form[i] == '0' ? !digit : value[i] != form[i])
        {
            return;
        }
    }

    if (sscanf(value, "%d-%d-%dT%d:%d:%d.%d", &year, &month, &day, &hour,
               &minute, &second, &millis) != 7
            || month < 1 || month > 12)
    {
        return;
    }

    leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;

    if (day < 1 || day > month_length[month - 1] + (month == 2 && leap)
            || hour > 23 || minute > 59 || second > 60) /* 60: a leap second */
    {
        return;
    }

    pos->fix_seconds = netrigctl_days_from_civil(year, month, day) * 86400
                       + hour * 3600 + minute * 60 + second;
    pos->fix_millis = millis;
    pos->valid |= RIG_POSITION_VALID_FIX_TIME;
}


/* A number of \get_position, from min to max, whatever the locale. */
static int netrigctl_position_number(const char *value, double min,
                                     double max, double *number)
{
    if (rigctl_parse_double(value, RIGCTL_DECIMAL_DOT_ONLY, number) != RIG_OK
            || !(*number >= min && *number <= max))
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}


/* One "Key: value" line of the \get_position answer.  Returns -RIG_EPROTO for
 * a value that cannot be right.  *latlon collects bit 0 for a latitude and
 * bit 1 for a longitude. */
static int netrigctl_position_line(char *line, struct rig_position *pos,
                                   int *latlon)
{
    char *value = strchr(line, ':');
    double number;
    int word;

    if (value == NULL)
    {
        return RIG_OK;
    }

    *value++ = '\0';

    if (*value == ' ')
    {
        value++;
    }

    if (*value == '\0')
    {
        return RIG_OK;          /* not known */
    }

    if (strcmp(line, "Latitude") == 0)
    {
        *latlon |= 1;
        return netrigctl_position_number(value, -90, 90, &pos->latitude);
    }

    if (strcmp(line, "Longitude") == 0)
    {
        *latlon |= 2;
        return netrigctl_position_number(value, -180, 180, &pos->longitude);
    }

    if (strcmp(line, "Altitude") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_ALTITUDE;
        return netrigctl_position_number(value, -DBL_MAX, DBL_MAX,
                                         &pos->altitude);
    }

    if (strcmp(line, "Speed") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_SPEED;
        return netrigctl_position_number(value, 0, DBL_MAX, &pos->speed);
    }

    if (strcmp(line, "Course") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_COURSE;
        return netrigctl_position_number(value, -360, 360, &pos->course);
    }

    if (strcmp(line, "Fix") == 0)
    {
        word = gps_fix_parse(value);

        if (word < 0)
        {
            return -RIG_EPROTO;
        }

        pos->fix = word;
    }
    else if (strcmp(line, "Origin") == 0)
    {
        word = gps_origin_parse(value);
        pos->origin = word < 0 ? RIG_POSITION_ORIGIN_UNKNOWN : word;
    }
    else if (strcmp(line, "Satellites") == 0)
    {
        if (netrigctl_position_number(value, 0, INT32_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->satellites = (int32_t) number;
        pos->valid |= RIG_POSITION_VALID_SATELLITES;
    }
    else if (strcmp(line, "HDOP") == 0)
    {
        if (netrigctl_position_number(value, 0, FLT_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->hdop = (float) number;
        pos->valid |= RIG_POSITION_VALID_HDOP;
    }
    else if (strcmp(line, "FixTime") == 0)
    {
        netrigctl_parse_fix_time(value, pos);
    }
    else if (strcmp(line, "Age") == 0)
    {
        if (netrigctl_position_number(value, 0, UINT32_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->age_ms = (uint32_t) number;
    }
    else if (strcmp(line, "Stale") == 0 && strcmp(value, "1") == 0)
    {
        pos->flags |= RIG_POSITION_FLAG_STALE;
    }

    /* Locator follows from the coordinates; other keys are of a newer server */
    return RIG_OK;
}


/* Asks the server's rigctld for its position.  The thirteen lines do not say
 * whether the fix time is GPS time, so RIG_POSITION_VALID_TIME_IS_GPS stays
 * clear: the time part of this work adds its own command for that. */
static int netrigctl_get_position(RIG *rig, struct rig_position *pos)
{
    const struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    int status = RIG_OK;
    int latlon = 0;
    int lines;
    int ret;

    memset(pos, 0, sizeof(*pos));

    if (!priv->has_get_position)
    {
        return -RIG_ENAVAIL;
    }

    /* held up to the RPRT line: no other command may read these lines */
    rig_lock(rig, 1);

    SNPRINTF(cmd, sizeof(cmd), "+\\get_position\n");
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        rig_lock(rig, 0);
        return ret < 0 ? ret : -RIG_EPROTO;
    }

    for (lines = 0; lines < NETRIGCTL_POSITION_MAX_LINES; lines++)
    {
        buf[strcspn(buf, "\r\n")] = '\0';

        if (strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0)
        {
            ret = parse_rprt_status(buf);

            if (ret != RIG_OK)
            {
                status = ret;
            }

            break;
        }

        /* read on after a bad line, so that the answer is used up */
        if (netrigctl_position_line(buf, pos, &latlon) != RIG_OK)
        {
            status = -RIG_EPROTO;
        }

        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            status = ret < 0 ? ret : -RIG_EPROTO;
            break;
        }
    }

    rig_lock(rig, 0);

    if (lines == NETRIGCTL_POSITION_MAX_LINES)
    {
        return -RIG_EPROTO;
    }

    if (latlon == 3)
    {
        pos->valid |= RIG_POSITION_VALID_LATLON;
    }

    return status;
}


int netrigctl_send_raw(RIG *rig, char *s)
{
    int ret;
    char buf[BUF_MAX];
    ret = netrigctl_transaction(rig, s, strlen(s), buf);
    return ret;
}


static int netrigctl_stream_open(RIG *rig, struct rig_stream *stream)
{
    int ret;
    /* Larger than CMD_MAX: type + format + rate + key=value options. */
    char cmd[160];
    char native_req[64] = "";
    char mtu_req[16] = "";
    char buf[BUF_MAX];
    hamlib_port_t *rp = RIGPORT(rig);
    struct rig_stream_net_session *sess;
    int stream_id = -1;
    int source_id = 0;
    int udp_port = -1;
    unsigned int subscribe_token = 0;
    int max_payload = -1;
    int conversions = -1;
    char host[256];
    const char *colon;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called type=%d\n", __func__, stream->type);

    /* Streaming commands require '+' ext_resp prefix. The server performs
     * any format conversion, so the full requested shape is forwarded:
     * channels (the server would otherwise default to 1 and serve
     * mislabeled data) and the native-only demand for it to enforce too —
     * by stage name, so the server refuses exactly the stages this client
     * required and converts the rest. */
    if (stream->config.require_native != RIG_STREAM_CONV_NONE)
    {
        char stages[48];

        if (stream_native_req_str(stream->config.require_native, stages,
                                  sizeof(stages)) < 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: cannot render require_native 0x%x\n",
                      __func__, (unsigned)stream->config.require_native);
            return -RIG_EINVAL;
        }

        SNPRINTF(native_req, sizeof(native_req), " require_native=%s", stages);
    }

    if (stream->config.mtu)
    {
        unsigned int mtu = stream->config.mtu;

        if (mtu > RIG_STREAM_MAX_DATAGRAM)
        {
            mtu = RIG_STREAM_MAX_DATAGRAM;
        }

        SNPRINTF(mtu_req, sizeof(mtu_req), " mtu=%u", mtu);
    }

    int len = snprintf(cmd, sizeof(cmd),
                       "+\\stream_open %s %s %d channels=%d%s%s\n",
                       stream_type_name(stream->type),
                       stream_format_name(stream->config.format),
                       stream->config.sample_rate, stream->config.channels,
                       native_req, mtu_req);

    if (len < 0 || (size_t)len >= sizeof(cmd))
    {
        return -RIG_EINVAL;
    }

    rig_lock(rig, 1);
    ret = netrigctl_transaction(rig, cmd, len, buf);

    if (ret < 0)
    {
        rig_lock(rig, 0);
        rig_debug(RIG_DEBUG_ERR, "%s: stream_open failed: %s\n",
                  __func__, rigerror(ret));
        return ret;
    }

    /* Parse ext_resp key:value lines (stream_id, source_id, udp_port,
     * subscribe_token, max_payload) terminated by an RPRT line. */
    char *saveptr = NULL;

    do
    {
        strtok_r(buf, "\r\n", &saveptr);

        if (strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0)
        {
            /* The RPRT value is already the (negative) Hamlib error code,
             * same convention as netrigctl_transaction(). */
            int rprt = atoi(buf + strlen(NETRIGCTL_RET));

            if (rprt != 0)
            {
                rig_lock(rig, 0);
                return rprt;
            }

            break;
        }

        if (sscanf(buf, "stream_id: %d", &stream_id) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: stream_id=%d\n",
                      __func__, stream_id);
        }
        else if (sscanf(buf, "source_id: %d", &source_id) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: source_id=%d\n",
                      __func__, source_id);
        }
        else if (sscanf(buf, "udp_port: %d", &udp_port) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: udp_port=%d\n",
                      __func__, udp_port);
        }
        else if (sscanf(buf, "subscribe_token: %u", &subscribe_token) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: subscribe_token=%u\n",
                      __func__, subscribe_token);
        }
        else if (sscanf(buf, "max_payload: %d", &max_payload) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: max_payload=%d\n",
                      __func__, max_payload);
        }
        else if (strncmp(buf, "conversions:", 12) == 0)
        {
            /* Comma-separated stage names; NONE (or, from an older
             * server, an empty value) = native stream. Unknown names are
             * skipped by the shared parser so a future server may add
             * stages without breaking this client. */
            conversions = stream_conversions_parse(buf + 12);
            rig_debug(RIG_DEBUG_VERBOSE, "%s: conversions=0x%x\n",
                      __func__, conversions);
        }

        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            break;
        }
    }
    while (1);

    {
        struct netrigctl_priv_data *priv =
            (struct netrigctl_priv_data *)STATE(rig)->priv;

        if (priv && stream_id >= 0 && priv->reclaimed_drain_valid
                && priv->reclaimed_drain_stream_id == stream_id)
        {
            netrigctl_clear_reclaimed_drain(priv);
        }
    }

    rig_lock(rig, 0);

    if (stream_id < 0 || udp_port <= 0 || udp_port > 65535)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: missing stream_id=%d or udp_port=%d\n",
                  __func__, stream_id, udp_port);
        return -RIG_EPROTO;
    }

    /* Adopt the server's effective (clamped) payload budget so this client
     * packetizes TX to match the negotiated path MTU. Clamp to the datagram
     * buffer capacity (leaving room for the header and an embedded time block)
     * so a malformed or hostile advertisement cannot drive an oversized write. */
    if (max_payload > 0)
    {
        int ceiling = RIG_STREAM_MAX_DATAGRAM - RIG_STREAM_HEADER_SIZE
                      - RIG_STREAM_TIME_BLOCK_SIZE;

        stream->max_payload = max_payload < ceiling ? max_payload : ceiling;
    }

    /* Conversion happens at the server, so its report is authoritative:
     * replace the locally computed indicator (an older server without the
     * line leaves the local value in place). */
    if (conversions >= 0)
    {
        stream->conversions = conversions;
    }

    /* Extract hostname from RIGPORT pathname (format "host:port") */
    strncpy(host, rp->pathname, sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    colon = strrchr(host, ':');

    if (colon)
    {
        host[colon - host] = '\0';
    }

    /* Allocate and initialize session */
    sess = calloc(1, sizeof(*sess));

    if (!sess)
    {
        return -RIG_ENOMEM;
    }

    sess->udp_sock = -1;
    sess->remote_stream_id = stream_id;
    sess->remote_source_id = source_id;
    sess->remote_udp_port = udp_port;
    sess->subscribe_token = (uint32_t)subscribe_token;
    sess->keepalive_interval_s = STATE(rig)->stream_keepalive_interval_s
                                 ? (int)STATE(rig)->stream_keepalive_interval_s
                                 : RIG_STREAM_NET_KEEPALIVE_INTERVAL;
    sess->stream = stream;
    sess->rx_first = 1;
    /* Rig-level transport_buffer defaults; per-stream config.transport_buffer_* overrides. */
    sess->transport_buffer_ms = STATE(rig)->stream_transport_buffer_ms;
    sess->transport_buffer_bytes = STATE(rig)->stream_transport_buffer_bytes;

    /* Create UDP socket to rigctld */
    if (rig_stream_net_udp_connect(sess, host, udp_port) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: UDP connect to %s:%d failed\n",
                  __func__, host, udp_port);
        free(sess);
        return -RIG_EIO;
    }

    /* Cache format invariants for per-packet header builds */
    sess->format_id = stream_format_to_id(stream->config.format);
    sess->sample_size = rig_stream_format_sample_size(stream->config.format);

    if (sess->sample_size <= 0)
    {
        sess->sample_size = 1;
    }

    stream->backend_priv = sess;

    /* RX streams subscribe to start the server's data flow. */
    if (stream->type == RIG_STREAM_TYPE_AUDIO_RX
            || stream->type == RIG_STREAM_TYPE_IQ_RX)
    {
        if (rig_stream_net_subscribe(sess, stream, 5000) < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: subscribe failed\n", __func__);
            rig_stream_net_session_cleanup(sess);
            stream->backend_priv = NULL;
            return -RIG_EIO;
        }
    }

    /* Start the receive thread for both directions: RX receives data and
     * control; TX receives PONG and async write-status frames from the
     * server, surfaced via rig_stream_wait_write_status(). */
    sess->rx_running = 1;
    sess->last_ping_sent = time(NULL);

    if (pthread_create(&sess->rx_thread, NULL,
                       rig_stream_net_rx_thread, stream) != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rx_thread create failed\n", __func__);
        sess->rx_running = 0;
        rig_stream_net_session_cleanup(sess);
        stream->backend_priv = NULL;
        return -RIG_EIO;
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: opened stream_id=%d udp_port=%d host=%s\n",
              __func__, stream_id, udp_port, host);

    return RIG_OK;
}


static int netrigctl_stream_close(RIG *rig, struct rig_stream *stream)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;
    struct rig_stream_net_session *sess;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    sess = (struct rig_stream_net_session *)stream->backend_priv;

    if (!sess)
    {
        return -RIG_EINVAL;
    }

    /* Stop RX thread if running, waking it immediately out of select() */
    if (sess->rx_running)
    {
        rig_stream_net_wake_rx(sess);
        pthread_join(sess->rx_thread, NULL);
    }

    rig_lock(rig, 1);

    if (priv && priv->reclaimed_drain_valid
            && priv->reclaimed_drain_stream_id == sess->remote_stream_id)
    {
        netrigctl_clear_reclaimed_drain(priv);
    }

    /* Streaming commands require '+' ext_resp prefix. */
    SNPRINTF(cmd, sizeof(cmd), "+\\stream_close %d\n", sess->remote_stream_id);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret >= 0)
    {
        if (strncmp(buf, "stream_close:", 13) == 0)
        {
            ret = read_string(RIGPORT(rig), (unsigned char *)buf, BUF_MAX,
                              "\n", 1, 0, 1);
        }

        if (ret >= 0)
        {
            ret = strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0
                  ? parse_rprt_status(buf) : -RIG_EPROTO;
        }
    }

    if (priv && priv->reclaimed_drain_valid
            && priv->reclaimed_drain_stream_id == sess->remote_stream_id)
    {
        netrigctl_clear_reclaimed_drain(priv);
    }

    rig_lock(rig, 0);

    if (ret < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: stream_close returned %s\n",
                  __func__, rigerror(ret));
    }

    rig_stream_net_session_cleanup(sess);
    stream->backend_priv = NULL;

    return ret;
}


static int netrigctl_stream_write(RIG *rig, struct rig_stream *stream,
                                  const void *buffer, size_t buffer_size,
                                  size_t *bytes_written, int timeout_ms,
                                  const struct rig_stream_write_info *info)
{
    struct rig_stream_net_session *sess;
    const unsigned char *p = buffer;
    size_t left = buffer_size, sent = 0, budget;
    int timed;

    (void)timeout_ms;  /* UDP sendto is non-blocking */

    sess = (struct rig_stream_net_session *)stream->backend_priv;

    if (!sess)
    {
        return -RIG_EINVAL;
    }

    /* A codec frame is one datagram: it cannot be cut. */
    if (stream->is_codec)
    {
        int ret = rig_stream_net_send_data(sess, stream, buffer, buffer_size,
                                           info);

        if (ret < 0) { return -RIG_EIO; }

        __atomic_add_fetch(&sess->tx_write_gen, 1, __ATOMIC_RELEASE);

        if (bytes_written) { *bytes_written = (size_t)ret; }

        return RIG_OK;
    }

    /* A write is not limited to one datagram -- locally it never is -- so cut
     * it into whole sample frames of at most the negotiated payload. A burst
     * target travels as an embedded time block; room is kept for it in every
     * datagram, as the first carries the target and SOB and the last EOB.
     * The server writes each datagram to its backend with that datagram's
     * flags, which is how a burst written in pieces looks anyway. */
    timed = info && (info->time_valid || info->flags);
    budget = stream->max_payload > 0 ? (size_t)stream->max_payload : 0;

    if (timed)
    {
        budget = budget > RIG_STREAM_TIME_BLOCK_SIZE
                 ? budget - RIG_STREAM_TIME_BLOCK_SIZE : 0;
    }

    if (stream->frame_bytes > 0)
    {
        budget -= budget % stream->frame_bytes;
    }

    if (budget == 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no room for a sample frame in a %d-byte "
                  "payload\n", __func__, stream->max_payload);
        return -RIG_EINVAL;
    }

    /* A zero-length PCM write carrying burst flags or a timed target still
     * emits one header+time-block datagram so EOB/SOB reaches the server. */
    if (left == 0)
    {
        if (timed)
        {
            if (rig_stream_net_send_data(sess, stream, p, 0, info) < 0)
            {
                return -RIG_EIO;
            }

            __atomic_add_fetch(&sess->tx_write_gen, 1, __ATOMIC_RELEASE);
        }

        if (bytes_written)
        {
            *bytes_written = 0;
        }

        return RIG_OK;
    }

    while (left > 0)
    {
        size_t n = left < budget ? left : budget;
        struct rig_stream_write_info part;
        const struct rig_stream_write_info *part_info = NULL;
        int ret;

        if (timed && sent == 0)
        {
            part = *info;

            if (n < left) { part.flags &= ~RIG_STREAM_TIME_FLAG_EOB; }

            part_info = &part;
        }
        else if (timed && n == left && (info->flags & RIG_STREAM_TIME_FLAG_EOB))
        {
            memset(&part, 0, sizeof(part));
            part.flags = RIG_STREAM_TIME_FLAG_EOB;
            part_info = &part;
        }

        ret = rig_stream_net_send_data(sess, stream, p, n, part_info);

        if (ret < 0)
        {
            /* What already went out stays sent: report it as a short
             * write, and the failure only when nothing could be sent. */
            if (sent == 0) { return -RIG_EIO; }

            break;
        }

        p += n;
        left -= n;
        sent += n;
    }

    if (sent > 0)
    {
        __atomic_add_fetch(&sess->tx_write_gen, 1, __ATOMIC_RELEASE);
    }

    if (bytes_written)
    {
        *bytes_written = sent;
    }

    return RIG_OK;
}


/* Send a simple stream command that takes only the stream_id argument. */
static int netrigctl_stream_simple_cmd(RIG *rig, struct rig_stream *stream,
                                       const char *cmd_name)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct rig_stream_net_session *sess;

    sess = (struct rig_stream_net_session *)stream->backend_priv;

    if (!sess)
    {
        return -RIG_EINVAL;
    }

    rig_lock(rig, 1);
    SNPRINTF(cmd, sizeof(cmd), "+\\%s %d\n", cmd_name, sess->remote_stream_id);
    ret = netrigctl_transaction(rig, cmd, strlen(cmd), buf);

    if (ret >= 0)
    {
        size_t name_len = strlen(cmd_name);

        if (strncmp(buf, cmd_name, name_len) == 0 && buf[name_len] == ':')
        {
            ret = read_string(RIGPORT(rig), (unsigned char *)buf, BUF_MAX,
                              "\n", 1, 0, 1);
        }

        if (ret >= 0)
        {
            ret = strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0
                  ? parse_rprt_status(buf) : -RIG_EPROTO;
        }
    }

    rig_lock(rig, 0);
    return ret;
}


static int netrigctl_stream_pause(RIG *rig, struct rig_stream *stream)
{
    return netrigctl_stream_simple_cmd(rig, stream, "stream_pause");
}


static int netrigctl_stream_resume(RIG *rig, struct rig_stream *stream)
{
    return netrigctl_stream_simple_cmd(rig, stream, "stream_resume");
}


/* TX bypasses the local ring buffer (stream_write sends directly over UDP), so
 * the frontend's default flush would never drain the remote radio's TX FIFO.
 * Forward the flush while bounding the wait to timeout_ms and tracking any
 * unfinished reply so retries reuse it and later CAT commands cannot misread
 * a late RPRT status. */
static int netrigctl_stream_drain(RIG *rig, struct rig_stream *stream,
                                  int timeout_ms)
{
    struct netrigctl_priv_data *priv =
        (struct netrigctl_priv_data *)STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    struct rig_stream_net_session *sess;
    int64_t deadline_ms;
    uint32_t current_gen;
    int ret;
    int rprt_status = RIG_OK;

    if (!priv || !stream || !stream->backend_priv)
    {
        return -RIG_EINVAL;
    }

    sess = (struct rig_stream_net_session *)stream->backend_priv;
    int budget_ms = timeout_ms < 0
                    ? (rp->timeout > 0 ? rp->timeout : 10000)
                    : timeout_ms;
    deadline_ms = rig_monotonic_ms() + budget_ms;

    ret = rig_lock_until(rig, deadline_ms);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (rig_is_closing(rig))
    {
        rig_lock(rig, 0);
        return -RIG_ENAVAIL;
    }

    if (priv->control_desync_err != RIG_OK)
    {
        ret = priv->control_desync_err;
        rig_lock(rig, 0);
        return ret;
    }

    current_gen = __atomic_load_n(&sess->tx_write_gen, __ATOMIC_ACQUIRE);

    /* If an interleaved CAT command or another stream's drain reclaimed our
     * in-flight drain reply and no newer writes happened since, return that
     * cached terminal result directly without disturbing any other stream's
     * pending drain. */
    if (priv->reclaimed_drain_valid
            && priv->reclaimed_drain_stream_id == sess->remote_stream_id
            && priv->reclaimed_drain_gen == current_gen)
    {
        rprt_status = priv->reclaimed_drain_status;
        netrigctl_clear_reclaimed_drain(priv);
        rig_lock(rig, 0);
        return rprt_status;
    }

    /* Finish any prior drain for a different stream or an older write
     * generation before issuing a new \stream_drain command. */
    if (priv->pending_drain_phase != NETRIGCTL_DRAIN_IDLE
            && (priv->pending_drain_stream_id != sess->remote_stream_id
                || priv->pending_drain_gen != current_gen))
    {
        int stale_stream_id = priv->pending_drain_stream_id;
        uint32_t stale_gen = priv->pending_drain_gen;
        int stale_status = RIG_OK;

        ret = netrigctl_step_pending_drain_locked(rig, deadline_ms, 1,
            &stale_status);

        if (ret != RIG_OK)
        {
            rig_lock(rig, 0);
            return ret;
        }

        if (stale_stream_id != sess->remote_stream_id)
        {
            netrigctl_cache_reclaimed_drain(priv, stale_stream_id,
                                            stale_gen, stale_status);
        }
    }

    /* Reuse an already in-flight drain for this stream and write generation
     * instead of pipelining duplicate \stream_drain commands across short
     * timeout slices. If that earlier drain finished with a stale
     * -RIG_ETIMEOUT and budget remains, discard it and issue a fresh drain. */
    if (priv->pending_drain_phase != NETRIGCTL_DRAIN_IDLE)
    {
        ret = netrigctl_step_pending_drain_locked(rig, deadline_ms, 1,
            &rprt_status);

        if (ret != RIG_OK || rprt_status != -RIG_ETIMEOUT
                || rig_monotonic_ms() >= deadline_ms)
        {
            rig_lock(rig, 0);
            return ret == RIG_OK ? rprt_status : ret;
        }
    }

    if (timeout_ms != 0 && rig_monotonic_ms() >= deadline_ms)
    {
        rig_lock(rig, 0);
        return -RIG_ETIMEOUT;
    }

    {
        char cmd[CMD_MAX];
        int len = snprintf(cmd, sizeof(cmd), "+\\stream_drain %d\n",
                           sess->remote_stream_id);

        if (len < 0 || (size_t)len >= sizeof(cmd))
        {
            rig_lock(rig, 0);
            return -RIG_EINVAL;
        }

        if (priv->reclaimed_drain_valid
                && priv->reclaimed_drain_stream_id == sess->remote_stream_id)
        {
            netrigctl_clear_reclaimed_drain(priv);
        }

        ret = netrigctl_send_drain_locked(rig, rp->fd, cmd, len, deadline_ms);

        if (ret != RIG_OK)
        {
            if (ret != -RIG_ETIMEOUT && ret != -RIG_ENAVAIL)
            {
                priv->control_desync_err = ret;
            }

            rig_lock(rig, 0);
            return ret;
        }

        priv->pending_drain_phase = NETRIGCTL_DRAIN_WAIT_FIRST;
        priv->pending_drain_stream_id = sess->remote_stream_id;
        priv->pending_drain_gen = current_gen;
        priv->pending_drain_len = 0;
        priv->pending_drain_skipped = 0;
        priv->pending_drain_sent_ms = rig_monotonic_ms();
    }

    ret = netrigctl_step_pending_drain_locked(rig, deadline_ms, 1, &rprt_status);
    rig_lock(rig, 0);
    return ret == RIG_OK ? rprt_status : ret;
}


/*
 * Netrigctl rig capabilities.
 *
 * Each handle copies these defaults before applying the capabilities
 * advertised by its server.
 */

struct rig_caps netrigctl_caps =
{
    RIG_MODEL(RIG_MODEL_NETRIGCTL),
    .model_name =     "NET rigctl",
    .mfg_name =       "Hamlib",
    .version =        "20270101.0",
    .copyright =      "LGPL",
    .status =         RIG_STATUS_STABLE,
    .rig_type =       RIG_TYPE_OTHER,
    .targetable_vfo =      0,
    .ptt_type =       RIG_PTT_RIG_MICDATA,
    .dcd_type =       RIG_DCD_RIG,
    .port_type =      RIG_PORT_NETWORK,
    .timeout = 10000,  /* enough for the worst rig we have */
    .retry =   5,

    /* following fields updated in rig_state at opening time */
    .has_get_func =   RIG_FUNC_NONE,
    .has_set_func =   RIG_FUNC_NONE,
    .has_get_level =  RIG_LEVEL_NONE,
    .has_set_level =  RIG_LEVEL_NONE,
    .has_get_parm =    RIG_PARM_NONE,
    .has_set_parm =    RIG_PARM_NONE,

    .level_gran =      { },
    .ctcss_list =      NULL,
    .dcs_list =        NULL,
    .chan_list =   { },
    .transceive =     RIG_TRN_OFF,
    .attenuator =     { },
    .preamp =          { },
    .rx_range_list2 =  { RIG_FRNG_END, },
    .tx_range_list2 =  { RIG_FRNG_END, },
    .tuning_steps =  { },
    .filters =  { RIG_FLT_END, },
    .max_rit = 0,
    .max_xit = 0,
    .max_ifshift = 0,
    .priv =  NULL,

    .rig_init =     netrigctl_init,
    .rig_cleanup =  netrigctl_cleanup,
    .rig_open =     netrigctl_open,
    .rig_close =    netrigctl_close,

    .set_freq =     netrigctl_set_freq,
    .get_freq =     netrigctl_get_freq,
    .set_mode =     netrigctl_set_mode,
    .get_mode =     netrigctl_get_mode,
    .set_vfo =      netrigctl_set_vfo,
    .get_vfo =      netrigctl_get_vfo,

    .set_powerstat =  netrigctl_set_powerstat,
    .get_powerstat =  netrigctl_get_powerstat,
    .set_level =     netrigctl_set_level,
    .get_level =     netrigctl_get_level,
    .set_func =      netrigctl_set_func,
    .get_func =      netrigctl_get_func,
    .set_parm =      netrigctl_set_parm,
    .get_parm =      netrigctl_get_parm,

    .get_info =      netrigctl_get_info,


    .set_ptt =    netrigctl_set_ptt,
    .get_ptt =    netrigctl_get_ptt,
    .get_dcd =    netrigctl_get_dcd,
    .set_rptr_shift =     netrigctl_set_rptr_shift,
    .get_rptr_shift =     netrigctl_get_rptr_shift,
    .set_rptr_offs =  netrigctl_set_rptr_offs,
    .get_rptr_offs =  netrigctl_get_rptr_offs,
    .set_ctcss_tone =     netrigctl_set_ctcss_tone,
    .get_ctcss_tone =     netrigctl_get_ctcss_tone,
    .set_dcs_code =   netrigctl_set_dcs_code,
    .get_dcs_code =   netrigctl_get_dcs_code,
    .set_ctcss_sql =  netrigctl_set_ctcss_sql,
    .get_ctcss_sql =  netrigctl_get_ctcss_sql,
    .set_dcs_sql =    netrigctl_set_dcs_sql,
    .get_dcs_sql =    netrigctl_get_dcs_sql,
    .set_split_freq =     netrigctl_set_split_freq,
    .get_split_freq =     netrigctl_get_split_freq,
    .set_split_mode =     netrigctl_set_split_mode,
    .get_split_mode =     netrigctl_get_split_mode,
    .set_split_vfo =  netrigctl_set_split_vfo,
    .get_split_vfo =  netrigctl_get_split_vfo,
    .set_rit =    netrigctl_set_rit,
    .get_rit =    netrigctl_get_rit,
    .set_xit =    netrigctl_set_xit,
    .get_xit =    netrigctl_get_xit,
    .set_ts =     netrigctl_set_ts,
    .get_ts =     netrigctl_get_ts,
    .set_ant =    netrigctl_set_ant,
    .get_ant =    netrigctl_get_ant,
    .set_bank =   netrigctl_set_bank,
    .set_mem =    netrigctl_set_mem,
    .get_mem =    netrigctl_get_mem,
    .vfo_op =     netrigctl_vfo_op,
    .scan =       netrigctl_scan,
    .send_dtmf =  netrigctl_send_dtmf,
    .recv_dtmf =  netrigctl_recv_dtmf,
    .send_morse =  netrigctl_send_morse,
    .send_voice_mem =  netrigctl_send_voice_mem,
    .stop_morse =  netrigctl_stop_morse,
    .set_channel =    netrigctl_set_channel,
    .get_channel =    netrigctl_get_channel,
    .set_vfo_opt = netrigctl_set_vfo_opt,
    //.set_trn =    netrigctl_set_trn,
    //.get_trn =    netrigctl_get_trn,
    .power2mW =   netrigctl_power2mW,
    .mW2power =   netrigctl_mW2power,
    .password =   netrigctl_password,
    .set_lock_mode = netrigctl_set_lock_mode,
    .get_lock_mode = netrigctl_get_lock_mode,
    .get_position = netrigctl_get_position,

    .stream_open =   netrigctl_stream_open,
    .stream_close =  netrigctl_stream_close,
    .stream_write =  netrigctl_stream_write,
    .stream_drain =  netrigctl_stream_drain,
    .stream_pause =  netrigctl_stream_pause,
    .stream_resume = netrigctl_stream_resume,

    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
