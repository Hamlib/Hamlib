/*
 *  Hamlib Interface - network communication low-level support
 *  Copyright (c) 2021-2023 by Mikael Nousiainen
 *  Copyright (c) 2000-2012 by Stephane Fillod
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

/**
 * \addtogroup rig_internal
 * @{
 */

/**
 * \brief Network port IO
 * \file network.c
 */

/* Forcing WINVER in MinGW yanks in getaddrinfo(), but locks out Win95/Win98 */
/* #define WINVER 0x0501 */

#include "hamlib/config.h"

#include <stdlib.h>
#include <stdio.h>   /* Standard input/output definitions */
#include <string.h>  /* String function definitions */
#include <unistd.h>  /* UNIX standard function definitions */
#include <fcntl.h>   /* File control definitions */
#include <errno.h>   /* Error number definitions */
#include <sys/types.h>
#include <signal.h>
#include <pthread.h>

#ifdef HAVE_NETINET_IN_H
#  include <netinet/in.h>
#endif

#if HAVE_NETDB_H
#  include <netdb.h>
#endif

#ifdef HAVE_ARPA_INET_H
#  include <arpa/inet.h>
#endif

#if defined (HAVE_SYS_SOCKET_H) && defined (HAVE_SYS_IOCTL_H)
#  include <sys/socket.h>
#  include <sys/ioctl.h>
#elif HAVE_WS2TCPIP_H
#undef _WIN32_WINNT
// We need inet_pton to get defined  and 0x0600 does it
// Eventually we should be able to get rid of this hack
#define _WIN32_WINNT 0x0600
#  include <ws2tcpip.h>
#undef _WIN32_WINNT
// Then we'll go back to Server 2003
#define _WIN32_WINNT 0x0502
#  if defined(HAVE_WSPIAPI_H)
#    include <wspiapi.h>
#  endif
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "network.h"
#include "misc.h"
#include "asyncpipe.h"
#include "snapshot_data.h"

#ifdef HAVE_WINDOWS_H
// cppcheck-suppress missingInclude
#include "io.h"
#endif

#if defined(HAMLIB_TEST_MULTICAST) && !defined(_WIN32)
#include "multicast_test_hooks.h"

/* libc headers may redirect these symbols. */
#undef send
#define send multicast_test_send
#undef setsockopt
#define setsockopt multicast_test_setsockopt
#define rig_monotonic_ms multicast_test_monotonic_ms
#define hl_usleep multicast_test_usleep
#undef pthread_create
#define pthread_create multicast_test_pthread_create
#undef pthread_join
#define pthread_join multicast_test_pthread_join
#endif

#ifdef __MINGW32__
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
static int is_networked(char *address, int address_length);
#endif

//! @cond Doxygen_Suppress
#define NET_BUFFER_SIZE 8192
//! @endcond

#define MULTICAST_PUBLISHER_DATA_PACKET_TYPE_POLL       0x01
#define MULTICAST_PUBLISHER_DATA_PACKET_TYPE_TRANSCEIVE 0x02
#define MULTICAST_PUBLISHER_DATA_PACKET_TYPE_SPECTRUM   0x03

#pragma pack(push,1)
typedef struct multicast_publisher_data_packet_s
{
    uint8_t type;
    uint8_t padding;
    uint16_t data_length;
} __attribute__((packed)) multicast_publisher_data_packet;
#pragma pack(pop)

typedef struct multicast_publisher_args_s
{
    RIG *rig;
    int socket_fd;
    const char *multicast_addr;
    int multicast_port;

#if defined(WIN32) && defined(HAVE_WINDOWS_H)
    hamlib_async_pipe_t *data_pipe;
    // one record at a time into the pipe
    pthread_mutex_t write_lock;
#else
    int data_write_fd;
    int data_read_fd;
#endif
    /* Set by a stop: threads that wait for room in the queue give up */
    int stopping;
} multicast_publisher_args;

typedef struct multicast_publisher_priv_data_s
{
    pthread_t thread_id;
    multicast_publisher_args args;
    /* Threads that are handing over a record, under
     * multicast_publisher_writers_lock */
    int writers;
} multicast_publisher_priv_data;

typedef struct multicast_receiver_args_s
{
    RIG *rig;
    int socket_fd;
    const char *multicast_addr;
    int multicast_port;
} multicast_receiver_args;

typedef struct multicast_receiver_priv_data_s
{
    pthread_t thread_id;
    multicast_receiver_args args;
} multicast_receiver_priv_data;

static void handle_error(enum rig_debug_level_e lvl, const char *msg)
{
    int e;
#ifdef __MINGW32__
    LPVOID lpMsgBuf;

    lpMsgBuf = (LPVOID)"Unknown error";
    e = WSAGetLastError();

    if (FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER
                      | FORMAT_MESSAGE_FROM_SYSTEM
                      | FORMAT_MESSAGE_IGNORE_INSERTS,
                      NULL,
                      e,
                      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                      // Default language
                      (LPTSTR)&lpMsgBuf,
                      0,
                      NULL))
    {
        rig_debug(lvl, "%s: Network error %d: %s\n", msg, e, (char *)lpMsgBuf);
        LocalFree(lpMsgBuf);
    }
    else
    {
        rig_debug(lvl, "%s: Network error %d\n", msg, e);
    }

#else
    e = errno;
    rig_debug(lvl, "%s: Network error %d: %s\n", msg, e, strerror(e));
#endif
}

#define TRACE rig_debug(RIG_DEBUG_ERR, "TRACE %s(%d)\n", __func__,__LINE__);

/* Take a Winsock reference for one socket of our own.
 *
 * Winsock counts references: every successful WSAStartup() needs its own
 * WSACleanup(), and releasing the last one stops every socket in the process,
 * cancelling whatever they were doing. So one reference is taken per socket
 * this file opens -- a port, the multicast publisher, the multicast receiver --
 * and given back by network_deinit() when that socket closes. Closing one can
 * then never pull Winsock out from under another, or from under the
 * application. Elsewhere is not our business: anything else in the process
 * holds its own references. */
static int network_init()
{
    int retval = -RIG_EINTERNAL;
#ifdef __MINGW32__
    WSADATA wsadata;

    retval = WSAStartup(MAKEWORD(1, 1), &wsadata);

    if (retval != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error creating socket, WSAStartup ret=%d\n",
                  __func__, retval);
        return (-RIG_EIO);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: WSAStartup OK\n", __func__);
    retval = RIG_OK;
#else
    retval = RIG_OK;

#endif
    return retval;
}

/* Give back the reference network_init() took for one socket. */
static void network_deinit()
{
#ifdef __MINGW32__
    int ret = WSACleanup();
    rig_debug(RIG_DEBUG_VERBOSE, "%s: WSACleanup ret=%d\n", __func__, ret);
#endif
}

/**
 * \brief Open network port using STATE(rig) data
 *
 * Open network port using STATE(rig) data.
 * NB: The signal PIPE will be ignored for the whole application.
 *
 * \param rp Port data structure (must spec port id eg hostname:port)
 * \param default_port Default network socket port
 * \return RIG_OK or < 0 if error
 */
int network_open(hamlib_port_t *rp, int default_port)
{
    int fd;             /* File descriptor for the port */
    int status;
    struct addrinfo hints, *res, *saved_res;
    struct in6_addr serveraddr;
    struct sockaddr_in client;
    char hoststr[256], portstr[6] = "";

#ifdef __MINGW32__
    status = network_init();

    if (status != RIG_OK) { return (status); }

#endif

    if (!rp)
    {
        network_deinit();
        return (-RIG_EINVAL);
    }

    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = NI_NUMERICSERV;
    hints.ai_family = AF_UNSPEC;

    if (rp->type.rig == RIG_PORT_UDP_NETWORK)
    {
        hints.ai_socktype = SOCK_DGRAM;
        rig_debug(RIG_DEBUG_VERBOSE, "%s: UDP connect\n", __func__);
    }
    else
    {
        hints.ai_socktype = SOCK_STREAM;
        rig_debug(RIG_DEBUG_VERBOSE, "%s: TCP connect\n", __func__);
    }

    if (rp->pathname[0] == ':' && rp->pathname[1] != ':')
    {
        SNPRINTF(portstr, sizeof(portstr) - 1, "%s", rp->pathname + 1);
    }
    else
    {
        if (strlen(rp->pathname))
        {
            status = parse_hoststr(rp->pathname, sizeof(rp->pathname), hoststr, portstr);

            if (status != RIG_OK)
            {
                network_deinit();
                return (status);
            }

            rig_debug(RIG_DEBUG_TRACE, "%s: hoststr=%s, portstr=%s\n", __func__, hoststr,
                      portstr);

        }

        if (strlen(portstr) == 0)
        {
            SNPRINTF(portstr, sizeof(portstr), "%d", default_port);
        }
    }

    status = inet_pton(AF_INET, hoststr, &serveraddr);

    if (status == 1) /* valid IPv4 address */
    {
        hints.ai_family = AF_INET;
        hints.ai_flags |= AI_NUMERICHOST;
    }
    else
    {
        status = inet_pton(AF_INET6, hoststr, &serveraddr);

        if (status == 1) /* valid IPv6 address */
        {
            hints.ai_family = AF_INET6;
            hints.ai_flags |= AI_NUMERICHOST;
        }
    }

    status = getaddrinfo(hoststr, portstr, &hints, &res);

    if (status == 0 && res->ai_family == AF_INET6)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: Using IPV6\n", __func__);
        //inet_pton(AF_INET6, hoststr, &h_addr.sin6_addr);
    }

    if (status != 0)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: cannot get host \"%s\": %s\n",
                  __func__,
                  rp->pathname,
                  gai_strerror(status));
        network_deinit();
        return (-RIG_ECONF);
    }

    saved_res = res;

    /* we don't want a signal when connection get broken */
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif

    do
    {
        char msg[1024];
        fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);

        if (fd < 0)
        {
            handle_error(RIG_DEBUG_ERR, "socket");
            freeaddrinfo(saved_res);
            network_deinit();
            return (-RIG_EIO);
        }

        if (connect(fd, res->ai_addr, res->ai_addrlen) == 0)
        {
            break;
        }

        SNPRINTF(msg, sizeof(msg), "connect to %s failed, (trying next interface)",
                 rp->pathname);
        handle_error(RIG_DEBUG_WARN, msg);

#ifdef __MINGW32__
        closesocket(fd);
#else
        close(fd);
#endif
    }
    while ((res = res->ai_next) != NULL);

    freeaddrinfo(saved_res);

    if (NULL == res)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: failed to connect to %s\n",
                  __func__,
                  rp->pathname);
        network_deinit();
        return (-RIG_EIO);
    }

    rp->fd = fd;

    socklen_t clientLen = sizeof(client);
    getsockname(rp->fd, (struct sockaddr *)&client, &clientLen);
    rig_debug(RIG_DEBUG_TRACE, "%s: client port=%d\n", __func__, client.sin_port);
    rp->client_port = client.sin_port;

    return (RIG_OK);
}


// flush and keep what gets flushed based on stopset
// Used by SmartSDR backend for example
// return # of bytes read
int network_flush2(hamlib_port_t *rp, unsigned char *stopset, char *buf,
                   int buf_len)
{
#ifdef __MINGW32__
    ULONG len;
#else
    uint len;
#endif

    // nothing can be stored, so nothing is consumed
    if (buf_len <= 0)
    {
        return 0;
    }

#ifdef __MINGW32__
    int ret = ioctlsocket(rp->fd, FIONREAD, &len);
#else
    int ret = ioctl(rp->fd, FIONREAD, &len);
#endif

    if (ret != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: ioctl err '%s'\n", __func__, strerror(errno));
        return 0;
    }

    if (len > 0)
    {
        buf[0] = 0;

        // read_string() needs room for the terminating NUL
        if (len >= (unsigned int) buf_len) { len = buf_len - 1; }

        read_string(rp, (unsigned char *)buf, len + 1, (char *)stopset, 1, 0, 1);
    }

    return len;
}
/**
 * \brief Clears any data in the read buffer of the socket
 *
 * \param rp Port data structure
 */
void network_flush(hamlib_port_t *rp)
{
#ifdef __MINGW32__
    ULONG len;
#else
    uint len;
#endif

    char buffer[NET_BUFFER_SIZE] = { 0 };

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    for (;;)
    {
        int ret;
        len = 0;
#ifdef __MINGW32__
        ret = ioctlsocket(rp->fd, FIONREAD, &len);
#else
        ret = ioctl(rp->fd, FIONREAD, &len);
#endif

        if (ret != 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: ioctl err '%s'\n", __func__, strerror(errno));
            break;
        }

        if (len > 0)
        {
            int len_read = 0;
            rig_debug(RIG_DEBUG_WARN,
                      "%s: network data clear: ret=%d, len=%d\n",
                      __func__, ret, (int)len);
            len_read = recv(rp->fd, buffer, len < NET_BUFFER_SIZE ? len : NET_BUFFER_SIZE,
                            0);

            if (len_read < 0)   // -1 indicates error occurred
            {
                rig_debug(RIG_DEBUG_ERR, "%s: read error '%s'\n", __func__, strerror(errno));
                break;
            }

            rig_debug(RIG_DEBUG_WARN,
                      "%s: network data cleared: ret=%d, len_read=%d/0x%x\n",
                      __func__,
                      ret, len_read, len_read);
            dump_hex((unsigned char *)buffer, len_read);
        }
        else
        {
            break;
        }
    }
}


//! @cond Doxygen_Suppress
static int network_close_socket(int fd)
{
#ifdef __MINGW32__
    return closesocket(fd);
#else
    return close(fd);
#endif
}

int network_close(hamlib_port_t *rp)
{
    int ret = 0;

    /* -1 marks a closed port; a process started without stdin gets socket 0 */
    if (rp->fd != -1)
    {
        ret = network_close_socket(rp->fd);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: close socket ret=%d\n", __func__, ret);
        rp->fd = -1;
        /* the reference network_open() took for this socket; a port that was
         * never opened, or is closed twice, holds none */
        network_deinit();
    }

    return (ret);
}
//! @endcond

//TODO See defn in rig.c
//extern void sync_callback(int lock);

//! @cond Doxygen_Suppress

#define MULTICAST_DATA_PIPE_TIMEOUT_MILLIS 1000
#define MULTICAST_DATA_PIPE_TIMEOUT_USEC 100000

/* The longest record for the publisher thread: a header, a spectrum line and
 * its data */
#define MULTICAST_PUBLISHER_RECORD_SIZE \
    (sizeof(multicast_publisher_data_packet) \
     + sizeof(struct rig_spectrum_line) + HAMLIB_MAX_SPECTRUM_DATA)

/* How handing over a record ended.  What went wrong is logged by the caller
 * once its thread has left the publisher: a log callback of the application
 * can take its time, or close the rig */
enum multicast_publisher_write_outcome
{
    MULTICAST_PUBLISHER_WRITTEN,
    MULTICAST_PUBLISHER_STOPPING,
    MULTICAST_PUBLISHER_NO_ROOM,
    MULTICAST_PUBLISHER_WRITE_FAILED,
    MULTICAST_PUBLISHER_WRITE_SHORT
};

#if defined(WIN32) && defined(HAVE_WINDOWS_H)

static int multicast_publisher_create_data_pipe(multicast_publisher_priv_data
        *mcast_publisher_priv)
{
    int status;

    /* The write lock lives as long as the pipe */
    if (pthread_mutex_init(&mcast_publisher_priv->args.write_lock, NULL) != 0)
    {
        return (-RIG_EINTERNAL);
    }

    status = async_pipe_create(&mcast_publisher_priv->args.data_pipe,
                               PIPE_BUFFER_SIZE_DEFAULT, MULTICAST_DATA_PIPE_TIMEOUT_MILLIS);

    if (status != 0)
    {
        pthread_mutex_destroy(&mcast_publisher_priv->args.write_lock);
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data pipe creation failed with status=%d, err=%s\n",
                  __func__,
                  status, strerror(errno));
        return (-RIG_EINTERNAL);
    }

    return (RIG_OK);
}

static void multicast_publisher_close_data_pipe(multicast_publisher_priv_data
        *mcast_publisher_priv)
{
    if (mcast_publisher_priv->args.data_pipe != NULL)
    {
        async_pipe_close(mcast_publisher_priv->args.data_pipe);
        mcast_publisher_priv->args.data_pipe = NULL;
        pthread_mutex_destroy(&mcast_publisher_priv->args.write_lock);
    }
}

static void multicast_publisher_write_unlock(void *write_lock)
{
    pthread_mutex_unlock((pthread_mutex_t *) write_lock);
}

static enum multicast_publisher_write_outcome multicast_publisher_write_data(
    multicast_publisher_args *mcast_publisher_args, size_t length,
    const unsigned char *data, ssize_t *result, int *error)
{
    int stopping;

    /* A thread cancelled in here gives the lock back */
    pthread_mutex_lock(&mcast_publisher_args->write_lock);
    pthread_cleanup_push(multicast_publisher_write_unlock,
                         &mcast_publisher_args->write_lock);
    /* Those that waited for the lock do not each take their second of a
     * full pipe from a publisher that is being stopped */
    stopping = __atomic_load_n(&mcast_publisher_args->stopping,
                               __ATOMIC_ACQUIRE);

    if (!stopping)
    {
        *result = async_pipe_write_quiet(
                      mcast_publisher_args->data_pipe, data, length,
                      MULTICAST_DATA_PIPE_TIMEOUT_MILLIS, error);
    }

    pthread_cleanup_pop(1);

    if (stopping)
    {
        return MULTICAST_PUBLISHER_STOPPING;
    }

    if (*result < 0)
    {
        return MULTICAST_PUBLISHER_WRITE_FAILED;
    }

    if (*result != length)
    {
        return MULTICAST_PUBLISHER_WRITE_SHORT;
    }

    return MULTICAST_PUBLISHER_WRITTEN;
}

static int multicast_publisher_read_data(multicast_publisher_args
        const *mcast_publisher_args, size_t length, unsigned char *data)
{
    ssize_t result;

    result = async_pipe_wait_for_data(mcast_publisher_args->data_pipe, 100);

    if (result < 0)
    {
        // Timeout is expected when there is no data
        if (result != -RIG_ETIMEOUT)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: error waiting for multicast publisher data, result=%ld\n", __func__,
                      (long) result);
        }

        return (result);
    }

    result = async_pipe_read(mcast_publisher_args->data_pipe, data, length,
                             MULTICAST_DATA_PIPE_TIMEOUT_MILLIS);

    if (result < 0)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: error reading multicast publisher data, result=%ld\n", __func__,
                  (long) result);
        return (-RIG_EIO);
    }

    if (result != length)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: could not read from multicast publisher data pipe, expected %ld bytes, read %ld bytes\n",
                  __func__, (long) length, (long) result);
        return (-RIG_EIO);
    }

    return (RIG_OK);
}

static int multicast_publisher_read_record(multicast_publisher_args
        const *mcast_publisher_args, size_t size, unsigned char *record,
        size_t *length)
{
    multicast_publisher_data_packet packet;
    int result;

    result = multicast_publisher_read_data(mcast_publisher_args, sizeof(packet),
                                           record);

    if (result < 0)
    {
        return (result);
    }

    memcpy(&packet, record, sizeof(packet));

    if (packet.data_length > size - sizeof(packet))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data error, %d bytes are too many\n",
                  __func__, (int) packet.data_length);
        return (-RIG_EPROTO);
    }

    if (packet.data_length > 0)
    {
        result = multicast_publisher_read_data(mcast_publisher_args,
                                               packet.data_length,
                                               record + sizeof(packet));

        if (result < 0)
        {
            return (result);
        }
    }

    *length = sizeof(packet) + packet.data_length;

    return (RIG_OK);
}

#else

/*
 * One datagram for each record: it is queued whole or not at all, also when
 * the thread that writes it is cancelled.  So threads need no lock to keep
 * their records apart, and each one that waits for room can be cancelled.
 */
static int multicast_publisher_create_data_pipe(multicast_publisher_priv_data
        *mcast_publisher_priv)
{
    int data_pipe_fds[2];
    unsigned char record[MULTICAST_PUBLISHER_RECORD_SIZE] = { 0 };
    /* Room for about sixty spectrum lines, or for one where a system refuses
     * that much */
    static const int sizes[] = { 128 * 1024, 4096 };
    int fits = 0;
    int status;
    int i;

    status = socketpair(AF_UNIX, SOCK_DGRAM, 0, data_pipe_fds);

    if (status != 0)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data pipe creation failed with status=%d, err=%s\n",
                  __func__,
                  status, strerror(errno));
        return (-RIG_EINTERNAL);
    }

    for (i = 0; i < 2 && !fits; i++)
    {
        int size = sizes[i];

        /* A default send buffer can be shorter than a record (macOS: 2048
         * bytes).  Where a system refuses the size its default stays, and the
         * check below decides */
        setsockopt(data_pipe_fds[1], SOL_SOCKET, SO_SNDBUF, &size,
                   sizeof(size));
        setsockopt(data_pipe_fds[0], SOL_SOCKET, SO_RCVBUF, &size,
                   sizeof(size));

        /* Whatever room the system gave, the longest record has to pass
         * through the empty queue, or a writer would wait for room that
         * never comes */
        fits = send(data_pipe_fds[1], record, sizeof(record), MSG_DONTWAIT)
               == (ssize_t) sizeof(record)
               && recv(data_pipe_fds[0], record, sizeof(record), MSG_DONTWAIT)
               == (ssize_t) sizeof(record);
    }

    if (!fits)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: the multicast publisher data pipe has no room for a record: %s\n",
                  __func__, strerror(errno));
        close(data_pipe_fds[0]);
        close(data_pipe_fds[1]);
        return (-RIG_EINTERNAL);
    }

    mcast_publisher_priv->args.data_read_fd = data_pipe_fds[0];
    mcast_publisher_priv->args.data_write_fd = data_pipe_fds[1];

    return (RIG_OK);
}

static void multicast_publisher_close_data_pipe(multicast_publisher_priv_data
        *mcast_publisher_priv)
{
    if (mcast_publisher_priv->args.data_read_fd != -1)
    {
        close(mcast_publisher_priv->args.data_read_fd);
        mcast_publisher_priv->args.data_read_fd = -1;
    }

    if (mcast_publisher_priv->args.data_write_fd != -1)
    {
        close(mcast_publisher_priv->args.data_write_fd);
        mcast_publisher_priv->args.data_write_fd = -1;
    }
}

static enum multicast_publisher_write_outcome multicast_publisher_write_data(
    const multicast_publisher_args *mcast_publisher_args, size_t length,
    const unsigned char *data, ssize_t *result, int *error)
{
    int fd = mcast_publisher_args->data_write_fd;
    int64_t deadline = rig_monotonic_ms() + MULTICAST_DATA_PIPE_TIMEOUT_MILLIS;

    /* A full queue, or a system short of buffers, takes no record now.  The
     * wait ends after the time a full pipe gets on Windows, as not every
     * thread that publishes is cancelled when it is stopped (the poll thread
     * is joined); the sleep is where one that is can be cancelled.  No
     * attempt is made once the time is over or the publisher is stopping */
    while ((*result = send(fd, data, length, MSG_DONTWAIT)) < 0
            && (errno == ENOBUFS || errno == EAGAIN || errno == EWOULDBLOCK))
    {
        int64_t remaining = deadline - rig_monotonic_ms();

        if (remaining > 0
                && !__atomic_load_n(&mcast_publisher_args->stopping,
                                    __ATOMIC_ACQUIRE))
        {
            hl_usleep((remaining < 10 ? remaining : 10) * 1000);
            remaining = deadline - rig_monotonic_ms();
        }

        if (__atomic_load_n(&mcast_publisher_args->stopping, __ATOMIC_ACQUIRE))
        {
            return MULTICAST_PUBLISHER_STOPPING;
        }

        if (remaining <= 0)
        {
            return MULTICAST_PUBLISHER_NO_ROOM;
        }
    }

    if (*result < 0)
    {
        *error = errno;
        return MULTICAST_PUBLISHER_WRITE_FAILED;
    }

    if (*result != length)
    {
        return MULTICAST_PUBLISHER_WRITE_SHORT;
    }

    return MULTICAST_PUBLISHER_WRITTEN;
}

static int multicast_publisher_read_record(const multicast_publisher_args
        *mcast_publisher_args, size_t size, unsigned char *record,
        size_t *length)
{
    int fd = mcast_publisher_args->data_read_fd;
    fd_set rfds;
    struct timeval timeout;
    ssize_t result;
    int retval;

    timeout.tv_sec = 0;
    timeout.tv_usec = MULTICAST_DATA_PIPE_TIMEOUT_USEC;

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);

    retval = select(fd + 1, &rfds, NULL, NULL, &timeout);

    if (retval == 0)
    {
        return (-RIG_ETIMEOUT);
    }

    if (retval < 0)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s(): select() failed when reading multicast publisher data: %s\n",
                  __func__,
                  strerror(errno));

        return -RIG_EIO;
    }

    result = recv(fd, record, size, 0);

    if (result < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error reading multicast publisher data: %s\n",
                  __func__, strerror(errno));
        return (-RIG_EIO);
    }

    *length = result;

    return (RIG_OK);
}

#endif

/* The publisher from when it is whole and its thread runs until that thread
 * has ended, otherwise NULL */
static multicast_publisher_priv_data *multicast_publisher_ready(RIG *rig)
{
    return __atomic_load_n(&STATE(rig)->multicast_publisher_priv_data,
                           __ATOMIC_ACQUIRE);
}

/* A stop closes the queue, and a descriptor number that is closed can be given
 * to anything the application opens next.  So a thread counts itself in
 * before it hands over a record, and a stop waits until all have left. */
static pthread_mutex_t multicast_publisher_writers_lock =
    PTHREAD_MUTEX_INITIALIZER;

/* The publisher of the rig, for one record; NULL if there is none or it is
 * being stopped */
static multicast_publisher_priv_data *multicast_publisher_enter(RIG *rig)
{
    multicast_publisher_priv_data *mcast_publisher_priv;

    pthread_mutex_lock(&multicast_publisher_writers_lock);
    mcast_publisher_priv = multicast_publisher_ready(rig);

    if (mcast_publisher_priv != NULL)
    {
        if (mcast_publisher_priv->args.stopping)
        {
            mcast_publisher_priv = NULL;
        }
        else
        {
            mcast_publisher_priv->writers++;
        }
    }

    pthread_mutex_unlock(&multicast_publisher_writers_lock);

    return mcast_publisher_priv;
}

/* Also the cleanup handler of a thread that is cancelled with its record */
static void multicast_publisher_leave(void *arg)
{
    multicast_publisher_priv_data *mcast_publisher_priv = arg;

    pthread_mutex_lock(&multicast_publisher_writers_lock);
    mcast_publisher_priv->writers--;
    pthread_mutex_unlock(&multicast_publisher_writers_lock);
}

/* Lets no thread hand over a record any more, and waits for those that do:
 * each leaves at once, or when its write is over */
static void multicast_publisher_close_to_writers(multicast_publisher_priv_data
        *mcast_publisher_priv)
{
    int writers;

    pthread_mutex_lock(&multicast_publisher_writers_lock);
    __atomic_store_n(&mcast_publisher_priv->args.stopping, 1, __ATOMIC_RELEASE);
    writers = mcast_publisher_priv->writers;
    pthread_mutex_unlock(&multicast_publisher_writers_lock);

    while (writers > 0)
    {
        // Long enough to be a sleep on Windows too, not a busy wait
        hl_usleep(5 * 1000);
        pthread_mutex_lock(&multicast_publisher_writers_lock);
        writers = mcast_publisher_priv->writers;
        pthread_mutex_unlock(&multicast_publisher_writers_lock);
    }
}

/* Hands one record to the publisher thread */
static int multicast_publisher_write_record(RIG *rig, size_t length,
        const unsigned char *record)
{
    multicast_publisher_priv_data *mcast_publisher_priv =
        multicast_publisher_enter(rig);
    enum multicast_publisher_write_outcome outcome;
    ssize_t result = 0;
    int error = 0;

    if (mcast_publisher_priv == NULL)
    {
        // Stopped since the caller looked
        return RIG_OK;
    }

    pthread_cleanup_push(multicast_publisher_leave, mcast_publisher_priv);
    outcome = multicast_publisher_write_data(&mcast_publisher_priv->args,
              length, record, &result, &error);
    pthread_cleanup_pop(1);

    switch (outcome)
    {
    case MULTICAST_PUBLISHER_WRITTEN:
        return RIG_OK;

    case MULTICAST_PUBLISHER_STOPPING:
        // The record of a publisher that is being stopped
        break;

    case MULTICAST_PUBLISHER_NO_ROOM:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: the multicast publisher took no record for %d ms, one is dropped\n",
                  __func__, MULTICAST_DATA_PIPE_TIMEOUT_MILLIS);
        break;

    case MULTICAST_PUBLISHER_WRITE_FAILED:
#if defined(WIN32) && defined(HAVE_WINDOWS_H)
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast pipe write failed, result=%d, Windows error %d\n",
                  __func__, (int) result, error);
#else
        rig_debug(RIG_DEBUG_ERR,
                  "%s: error writing to multicast publisher data pipe, result=%d, err=%s\n",
                  __func__, (int) result, error != 0 ? strerror(error) : "-");
#endif
        break;

    case MULTICAST_PUBLISHER_WRITE_SHORT:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: could not write to multicast publisher data pipe, expected %ld bytes, wrote %ld bytes\n",
                  __func__, (long) length, (long) result);
        break;
    }

    return -RIG_EIO;
}

int network_publish_rig_poll_data(RIG *rig)
{
    multicast_publisher_data_packet packet =
    {
        .type = MULTICAST_PUBLISHER_DATA_PACKET_TYPE_POLL,
        .padding = 0,
        .data_length = 0,
    };

    if (multicast_publisher_ready(rig) == NULL)
    {
        // Silently ignore call if multicast publisher is not enabled
        return RIG_OK;
    }

    return multicast_publisher_write_record(rig, sizeof(packet),
                                            (unsigned char *) &packet);
}

int network_publish_rig_transceive_data(RIG *rig)
{
    multicast_publisher_data_packet packet =
    {
        .type = MULTICAST_PUBLISHER_DATA_PACKET_TYPE_TRANSCEIVE,
        .padding = 0,
        .data_length = 0,
    };

    if (multicast_publisher_ready(rig) == NULL)
    {
        // Silently ignore call if multicast publisher is not enabled
        return RIG_OK;
    }

    return multicast_publisher_write_record(rig, sizeof(packet),
                                            (unsigned char *) &packet);
}

int network_publish_rig_spectrum_data(RIG *rig, struct rig_spectrum_line *line)
{
    int result;
    unsigned char record[MULTICAST_PUBLISHER_RECORD_SIZE];
    unsigned char *data = record;
    multicast_publisher_data_packet packet =
    {
        .type = MULTICAST_PUBLISHER_DATA_PACKET_TYPE_SPECTRUM,
        .padding = 0,
        .data_length = sizeof(struct rig_spectrum_line) + line->spectrum_data_length,
    };

    if (multicast_publisher_ready(rig) == NULL)
    {
        // Silently ignore call if multicast publisher is not enabled
        return RIG_OK;
    }

    if (line->spectrum_data_length > HAMLIB_MAX_SPECTRUM_DATA)
    {
        // The publisher thread has no room for a longer line
        RETURNFUNC2(-RIG_EINVAL);
    }

    // The whole record in one piece, so that it is written in one go
    memcpy(data, &packet, sizeof(packet));
    data += sizeof(packet);
    memcpy(data, line, sizeof(struct rig_spectrum_line));
    data += sizeof(struct rig_spectrum_line);
    memcpy(data, line->spectrum_data, line->spectrum_data_length);
    data += line->spectrum_data_length;

    result = multicast_publisher_write_record(rig, data - record, record);

    RETURNFUNC2(result);
}

static int multicast_publisher_read_packet(multicast_publisher_args
        const *mcast_publisher_args,
        uint8_t *type, struct rig_spectrum_line *spectrum_line,
        size_t record_size, unsigned char *record)
{
    int result;
    size_t length;
    multicast_publisher_data_packet packet;
    const unsigned char *data = record + sizeof(packet);

    result = multicast_publisher_read_record(mcast_publisher_args, record_size,
             record, &length);

    if (result < 0)
    {
        return (result);
    }

    if (length < sizeof(packet))
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data error, a record of %d bytes\n",
                  __func__, (int) length);
        return (-RIG_EPROTO);
    }

    memcpy(&packet, record, sizeof(packet));

    if (length - sizeof(packet) != packet.data_length)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data error, expected %d bytes of data, got %d bytes\n",
                  __func__, (int) packet.data_length,
                  (int)(length - sizeof(packet)));
        return (-RIG_EPROTO);
    }

    switch (packet.type)
    {
    case MULTICAST_PUBLISHER_DATA_PACKET_TYPE_POLL:
    case MULTICAST_PUBLISHER_DATA_PACKET_TYPE_TRANSCEIVE:
        break;

    case MULTICAST_PUBLISHER_DATA_PACKET_TYPE_SPECTRUM:
        if (packet.data_length < sizeof(struct rig_spectrum_line))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: multicast publisher data error, %d bytes are no spectrum line\n",
                      __func__, (int) packet.data_length);
            return (-RIG_EPROTO);
        }

        memcpy(spectrum_line, data, sizeof(struct rig_spectrum_line));

        if (packet.data_length - sizeof(struct rig_spectrum_line) !=
                spectrum_line->spectrum_data_length)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: multicast publisher data error, expected %d bytes of spectrum data, got %d bytes\n",
                      __func__, (int)spectrum_line->spectrum_data_length,
                      (int)(packet.data_length - sizeof(struct rig_spectrum_line)));
            return (-RIG_EPROTO);
        }

        spectrum_line->spectrum_data = record + sizeof(packet)
                                       + sizeof(struct rig_spectrum_line);
        break;

    default:
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unexpected multicast publisher data packet type: %d\n", __func__,
                  packet.type);
        return (-RIG_EPROTO);
    }

    *type = packet.type;

    return (RIG_OK);
}

static void *multicast_publisher(void *arg)
{
    unsigned char record[MULTICAST_PUBLISHER_RECORD_SIZE];
    char snapshot_buffer[HAMLIB_MAX_SNAPSHOT_PACKET_SIZE];

    /* Not in the rig state yet when this thread starts */
    multicast_publisher_priv_data *mcast_publisher_priv = arg;
    struct multicast_publisher_args_s *args = &mcast_publisher_priv->args;
    RIG *rig = args->rig;
    struct rig_state *rs = STATE(rig);
    struct rig_spectrum_line spectrum_line;
    uint8_t packet_type = MULTICAST_PUBLISHER_DATA_PACKET_TYPE_SPECTRUM;

    struct sockaddr_in dest_addr;
    int socket_fd = args->socket_fd;
    ssize_t send_result;

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): Starting multicast publisher\n", __FILE__,
              __LINE__);

    snapshot_init();

    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = inet_addr(args->multicast_addr);
    dest_addr.sin_port = htons(args->multicast_port);

    while (__atomic_load_n(&rs->multicast_publisher_run, __ATOMIC_ACQUIRE))
    {
        int result;

        result = multicast_publisher_read_packet(args, &packet_type, &spectrum_line,
                 sizeof(record), record);

        if (result != RIG_OK)
        {
            if (result == -RIG_ETIMEOUT)
            {
                continue;
            }

            // TODO: how to detect closing of pipe, indicate with error code
            // TODO: error handling, flush pipe in case of error?
            hl_usleep(100 * 1000);
            continue;
        }

        result = snapshot_serialize(sizeof(snapshot_buffer), snapshot_buffer, rig,
                                    packet_type == MULTICAST_PUBLISHER_DATA_PACKET_TYPE_SPECTRUM ? &spectrum_line :
                                    NULL);

        if (result != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error serializing rig snapshot data, result=%d\n",
                      __func__, result);
            continue;
        }

        rig_debug(RIG_DEBUG_CACHE, "%s: sending rig snapshot data: %s\n", __func__,
                  snapshot_buffer);

        send_result = sendto(
                          socket_fd,
                          snapshot_buffer,
                          strlen(snapshot_buffer),
                          0,
                          (struct sockaddr *) &dest_addr,
                          sizeof(dest_addr)
                      );

        if (send_result < 0)
        {
            static int flag = 0;

            if (errno != 0 || flag == 0)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: error sending UDP packet: %s, send result=%d\n", __func__,
                          strerror(errno), (int)send_result);
                flag = 1;
            }
        }
    }

    __atomic_store_n(&rs->multicast_publisher_run, 0, __ATOMIC_RELEASE);

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): Stopped multicast publisher\n", __FILE__,
              __LINE__);
    return NULL;
}


#ifdef __MINGW32__

static int is_networked(char *address, int address_length)
{
    int count = 0;

    DWORD dwSize = 0;
    DWORD dwRetVal = 0;
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX;
    PIP_ADAPTER_ADDRESSES pAddresses = NULL;
    PIP_ADAPTER_ADDRESSES pCurrAddresses = NULL;
    PIP_ADAPTER_UNICAST_ADDRESS pUnicast = NULL;
    char ipString[INET6_ADDRSTRLEN]; // large enough for both IPv4 and IPv6
    address[0] = 0;

    // First call to determine actual memory size needed
    GetAdaptersAddresses(AF_UNSPEC, flags, NULL, NULL, &dwSize);
    pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(dwSize);

    // Second call to get the actual data
    dwRetVal = GetAdaptersAddresses(AF_UNSPEC, flags, NULL, pAddresses, &dwSize);

    if (dwRetVal == NO_ERROR)
    {
        for (pCurrAddresses = pAddresses; pCurrAddresses != NULL;
                pCurrAddresses = pCurrAddresses->Next)
        {
//            if (pCurrAddresses->IfType == IF_TYPE_IEEE80211) // Wireless adapter
            {
                char friendlyName[256];
                wcstombs(friendlyName, pCurrAddresses->FriendlyName, sizeof(friendlyName));
                rig_debug(RIG_DEBUG_VERBOSE, "%s: network IfType = %d, name=%s\n", __func__,
                          (int)pCurrAddresses->IfType, friendlyName);

                for (pUnicast = pCurrAddresses->FirstUnicastAddress; pUnicast != NULL;
                        pUnicast = pUnicast->Next)
                {
                    void *addr = NULL;

                    if (pUnicast->Address.lpSockaddr->sa_family == AF_INET) // IPv4 address
                    {
                        struct sockaddr_in *sa_in = (struct sockaddr_in *)pUnicast->Address.lpSockaddr;
                        addr = &(sa_in->sin_addr);
                    }

#if 0 // going to skip IPV6 for now -- should never need it on a local network
                    else if (pUnicast->Address.lpSockaddr->sa_family == AF_INET6) // IPv6 address
                    {
                        struct sockaddr_in6 *sa_in6 = (struct sockaddr_in6 *)
                                                      pUnicast->Address.lpSockaddr;
                        addr = &(sa_in6->sin6_addr);
                    }

#endif

                    // Convert IP address to string and ignore bad ones
                    if (addr)
                    {

                        if (inet_ntop(pUnicast->Address.lpSockaddr->sa_family, addr, ipString,
                                      sizeof(ipString)) != NULL)
                        {
                            // Use IP address if not 169.x.x.x
                            if (strncmp(ipString, "169", 3) != 0)
                            {
                                count++;

                                if (count > 1)
                                {
                                    rig_debug(RIG_DEBUG_VERBOSE,
                                              "%s: more than 1 address found...multicast may not work\n", __func__);
                                }

                                rig_debug(RIG_DEBUG_VERBOSE, "%s: Address: %s\n", ipString, ipString);
                                strncpy(address, ipString, address_length);
                            }
                        }
                    }
                }

                free(pAddresses);
                return 1; // Wireless and addresses printed
            }
        }
    }

    if (pAddresses)
    {
        free(pAddresses);
    }

    return 0; // Not wireless or no addresses found
}

int is_wireless()
{
    DWORD dwSize = 0;
    DWORD dwRetVal = 0;
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX;
    PIP_ADAPTER_ADDRESSES pAddresses = NULL, pCurrAddresses = NULL;

    // First call to determine actual memory size needed
    GetAdaptersAddresses(AF_UNSPEC, flags, NULL, pAddresses, &dwSize);
    pAddresses = (IP_ADAPTER_ADDRESSES *)malloc(dwSize);

    // Second call to get the actual data
    dwRetVal = GetAdaptersAddresses(AF_UNSPEC, flags, NULL, pAddresses, &dwSize);

    if (dwRetVal == NO_ERROR)
    {
        for (pCurrAddresses = pAddresses; pCurrAddresses != NULL;
                pCurrAddresses = pCurrAddresses->Next)
        {
            // printf("Adapter name: %s\n", pCurrAddresses->AdapterName);
            // printf("Adapter description: %ls\n", pCurrAddresses->Description);
            // printf("Adapter type: ");

            if (pCurrAddresses->IfType == IF_TYPE_IEEE80211)
            {
                //       printf("Wireless\n\n");
                return 1;
            }
            else
            {
                //      printf("Not Wireless\n\n");
            }
        }
    }
    else
    {
        //printf("GetAdaptersAddresses failed with error: %lu\n", dwRetVal);
    }

    if (pAddresses)
    {
        free(pAddresses);
    }

    return 0;
}
#else
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <ifaddrs.h>

static int is_networked(char *ipv4, int ipv4_length)
{
    struct ifaddrs *interfaces, *iface;
    char addr_str[INET_ADDRSTRLEN];

    // Get a list of all network interfaces
    if (getifaddrs(&interfaces) == -1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: getifaddrs failed: %s\n", __func__,
                  strerror(errno));
        return 0;
    }

    // Iterate through the list of interfaces
    for (iface = interfaces; iface != NULL; iface = iface->ifa_next)
    {
        if (iface->ifa_addr
                && iface->ifa_addr->sa_family == AF_INET)   // Check it is IP4
        {
            // Convert the linked list of interfaces to a human readable string
            struct sockaddr_in *sa = (struct sockaddr_in *) iface->ifa_addr;
            inet_ntop(AF_INET, &(sa->sin_addr), addr_str, INET_ADDRSTRLEN);

            if (strncmp(addr_str, "127", 3) == 0 && ipv4[0] == 0)
            {
                strncpy(ipv4, addr_str, ipv4_length);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: Can use %s\n", __func__, ipv4);
            }
            else if (strncmp(addr_str, "127", 3) != 0)
            {
                strncpy(ipv4, addr_str, ipv4_length);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: Will use %s\n", __func__, ipv4);
            }
        }
    }

    freeifaddrs(interfaces); // Free the linked list
    return strlen(ipv4) > 0 ;
}


#ifdef __linux__
#include <linux/wireless.h>
int is_wireless_linux(const char *ifname)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct iwreq pwrq;
    memset(&pwrq, 0, sizeof(pwrq));
    strncpy(pwrq.ifr_name, ifname, IFNAMSIZ - 1);

    if (ioctl(sock, SIOCGIWNAME, &pwrq) != -1)
    {
        close(sock);
        return 1;  // Wireless
    }

    close(sock);
    return 0;  // Not wireless
}

int is_wireless()
{
    struct ifaddrs *ifaddr, *ifa;

    if (getifaddrs(&ifaddr) == -1)
    {
        perror("getifaddrs");
        return 0;
    }

    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next)
    {
        if (ifa->ifa_addr == NULL)
        {
            continue;
        }

        int iswireless = is_wireless_linux(ifa->ifa_name);

        //printf("%s is %s\n", ifa->ifa_name, iswireless ? "wireless" : "not wireless");
        if (iswireless) {freeifaddrs(ifaddr); return 1;}
    }

    freeifaddrs(ifaddr);
    return 0;
}
#endif
#endif

static void *multicast_receiver(void *arg)
{
    char data[4096];
    char ip4[INET6_ADDRSTRLEN] = "";

    struct multicast_receiver_args_s *args = (struct multicast_receiver_args_s *)
            arg;
    RIG *rig = args->rig;
    struct rig_state *rs = STATE(rig);
    struct sockaddr_in dest_addr;
    int socket_fd = args->socket_fd;

    if (!__atomic_load_n(&rs->multicast_receiver_run, __ATOMIC_ACQUIRE))
    {
        return NULL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): Starting multicast receiver\n", __FILE__,
              __LINE__);

    if (!is_networked(ip4, sizeof(ip4)))
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: no network detected...disabling multicast receive\n", __func__);
        goto done;
    }

    int optval = 1;

#ifdef __MINGW32__

    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, (PCHAR)&optval,
                   sizeof(optval)) < 0)
#else
    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, &optval,
                   sizeof(optval)) < 0)
#endif
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling UDP address reuse: %s\n", __func__,
                  strerror(errno));
        goto done;
    }

    // Windows does not have SO_REUSEPORT. However, SO_REUSEADDR works in a similar way.
#if defined(SO_REUSEPORT)

    if (setsockopt(socket_fd, SOL_SOCKET, SO_REUSEPORT, &optval,
                   sizeof(optval)) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling UDP port reuse: %s\n", __func__,
                  strerror(errno));
        goto done;
    }


#endif

    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;
#ifdef __MINGW32__

    // Windows wireless cannot bind to multicast group addresses for some unknown reason
    // Update: it's not wireless causing the error we see but we'll leave the detection in place
    if (is_wireless())
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: wireless detected\n", __func__);

//        dest_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    }
    else
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: no wireless detected so INADDR_ANY is being used\n", __func__);
    }

#else
//    dest_addr.sin_addr.s_addr = inet_addr(args->multicast_addr);
    dest_addr.sin_addr.s_addr = inet_addr(args->multicast_addr);
#endif
    dest_addr.sin_port = htons(args->multicast_port);

    if (bind(socket_fd, (struct sockaddr *) &dest_addr, sizeof(dest_addr)) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error binding UDP socket to %s:%d: %s\n",
                  __func__,
                  args->multicast_addr, args->multicast_port, strerror(errno));
        goto done;
    }

    struct ip_mreq mreq;

    memset(&mreq, 0, sizeof(mreq));

    mreq.imr_multiaddr.s_addr = inet_addr(args->multicast_addr);

#ifdef __MINGW32__

    // we're not worrying about IPV6 right now as that will likely never occur on home network
    if (strlen(ip4) > 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: multicast binding to %s\n", __func__, ip4);
        mreq.imr_interface.s_addr = inet_addr(ip4);
    }
    else
#endif
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: multicast binding to INADDR_ANY\n", __func__);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    }

#ifdef __MINGW32__

    if (setsockopt(socket_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, (PCHAR)&mreq,
                   sizeof(mreq)) < 0)
#else
    if (setsockopt(socket_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                   sizeof(mreq)) < 0)
#endif
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error joining multicast group %s:%d: %s\n",
                  __func__,
                  args->multicast_addr, args->multicast_port, strerror(errno));

        if (errno != 0)
        {
            goto done;
        }

        rig_debug(RIG_DEBUG_VERBOSE, "%s: errno==0 so trying to continue\n", __func__);
    }

    while (__atomic_load_n(&rs->multicast_receiver_run, __ATOMIC_ACQUIRE))
    {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        fd_set rfds, efds;
        struct timeval timeout;
        int select_result;
        ssize_t result;

        timeout.tv_sec = 0;
        timeout.tv_usec = MULTICAST_DATA_PIPE_TIMEOUT_USEC;
        FD_ZERO(&rfds);
        FD_SET(socket_fd, &rfds);
        efds = rfds;

        select_result = select(socket_fd + 1, &rfds, NULL, &efds, &timeout);

        if (!__atomic_load_n(&rs->multicast_receiver_run, __ATOMIC_ACQUIRE))
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): pselect signal\n", __func__, __LINE__);
            break;
        }

        if (select_result == 0)
        {
            // Select timed out
            //rig_debug(RIG_DEBUG_ERR, "%s: select timeout\n", __FILE__);
            continue;
        }

        if (select_result <= 0)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s((%d): select() failed when reading UDP multicast socket data: %s\n",
                      __func__,
                      __LINE__,
                      strerror(errno));

            break;
        }

        if ((result = FD_ISSET(socket_fd, &efds)))
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s(%d): fd error when reading UDP multicast socket data: (%d)=%s\n", __func__,
                      __LINE__, (int)result, strerror(errno));
            break;
        }

        result = recvfrom(socket_fd, data, sizeof(data), 0,
                          (struct sockaddr *) &client_addr, &client_len);

        if (result <= 0)
        {
            if (result < 0)
            {
                if (errno == 0 || errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    continue;
                }

                rig_debug(RIG_DEBUG_ERR, "%s: error receiving from UDP socket %s:%d: %s\n",
                          __func__,
                          args->multicast_addr, args->multicast_port, strerror(errno));
            }

            break;
        }

        // TODO: handle commands from multicast clients
        rig_debug(RIG_DEBUG_VERBOSE, "%s: received %ld bytes of data: %.*s\n", __func__,
                  (long) result, (int) result, data);

        // TODO: if a new snapshot needs to be sent, call network_publish_rig_poll_data() and the publisher routine will send out a snapshot
        // TODO: new logic in publisher needs to be written for other types of responses
    }

done:
    __atomic_store_n(&rs->multicast_receiver_run, 0, __ATOMIC_RELEASE);

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): Stopped multicast receiver\n", __FILE__,
              __LINE__);
    return NULL;
}

//! @endcond

/**
 * \brief Start multicast publisher
 *
 * Start multicast publisher.  Like rig_open() and rig_close(), which start and
 * stop it, not for use concurrently with another start or stop on the rig.
 *
 * \param multicast_addr UDP address
 * \param multicast_port UDP socket port
 * \return RIG_OK or < 0 if error
 */
int network_multicast_publisher_start(RIG *rig, const char *multicast_addr,
                                      int multicast_port, enum multicast_item_e items)
{
    struct rig_state *rs = STATE(rig);
    multicast_publisher_priv_data *mcast_publisher_priv;
    int socket_fd;
    int status;
#ifdef __MINGW32__
    char ip4[32];
#endif

    ENTERFUNC;

    if (multicast_publisher_ready(rig) != NULL)
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): multicast publisher already running\n",
                  __FILE__, __LINE__);
        RETURNFUNC(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s(%d): multicast publisher address=%s, port=%d\n", __FILE__,
              __LINE__,
              multicast_addr, multicast_port);

#ifdef __MINGW32__

    if (!is_networked(ip4, sizeof(ip4)))
    {
        rig_debug(RIG_DEBUG_WARN, "%s: No network found...multicast disabled\n",
                  __func__);
        RETURNFUNC(RIG_OK);
    }

#endif

    if (multicast_addr == NULL || strcmp(multicast_addr, "0.0.0.0") == 0)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s(%d): not starting multicast publisher\n",
                  __FILE__, __LINE__);
        RETURNFUNC(RIG_OK);
    }

    status = network_init();

#ifdef __MINGW32__ // always RIG_OK if not Windows

    if (status != RIG_OK)
    {
        RETURNFUNC(status);
    }

#endif

    socket_fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (socket_fd < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error opening new UDP socket: %s", __func__,
                  strerror(errno));
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

    // Enable non-blocking mode
    u_long mode = 1;
#ifdef __MINGW32__

    if (ioctlsocket(socket_fd, FIONBIO, &mode) == SOCKET_ERROR)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling non-blocking mode for socket: %s",
                  __func__,
                  strerror(errno));
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

#else

    if (ioctl(socket_fd, FIONBIO, &mode) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling non-blocking mode for socket: %s",
                  __func__,
                  strerror(errno));
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

#endif

    if (items & RIG_MULTICAST_TRANSCEIVE)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d) MULTICAST_TRANSCEIVE enabled\n", __FILE__,
                  __LINE__);
    }

    if (items & RIG_MULTICAST_SPECTRUM)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d) MULTICAST_SPECTRUM enabled\n", __FILE__,
                  __LINE__);
    }

    rs->snapshot_packet_sequence_number = 0;
    __atomic_store_n(&rs->multicast_publisher_run, 0, __ATOMIC_RELEASE);
    mcast_publisher_priv = calloc(1, sizeof(multicast_publisher_priv_data));

    if (mcast_publisher_priv == NULL)
    {
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_ENOMEM);
    }

    mcast_publisher_priv->args.socket_fd = socket_fd;
    mcast_publisher_priv->args.multicast_addr = multicast_addr;
    mcast_publisher_priv->args.multicast_port = multicast_port;
    mcast_publisher_priv->args.rig = rig;

    status = multicast_publisher_create_data_pipe(mcast_publisher_priv);

    if (status < 0)
    {
        free(mcast_publisher_priv);
        network_close_socket(socket_fd);
        network_deinit();
        rig_debug(RIG_DEBUG_ERR,
                  "%s: multicast publisher data pipe creation failed, result=%d\n", __func__,
                  status);
        RETURNFUNC(-RIG_EINTERNAL);
    }

    /* Not left to the thread, which would undo a stop that came before it
     * ran */
    __atomic_store_n(&rs->multicast_publisher_run, 1, __ATOMIC_RELEASE);
    int err = pthread_create(&mcast_publisher_priv->thread_id, NULL,
                             multicast_publisher,
                             mcast_publisher_priv);

    if (err)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d) pthread_create error %s\n", __FILE__, __LINE__,
                  strerror(errno));
        __atomic_store_n(&rs->multicast_publisher_run, 0, __ATOMIC_RELEASE);
        multicast_publisher_close_data_pipe(mcast_publisher_priv);
        free(mcast_publisher_priv);
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EINTERNAL);
    }

    /* Other threads hand it their events from here on: it is whole and its
     * thread reads the queue */
    __atomic_store_n(&rs->multicast_publisher_priv_data, mcast_publisher_priv,
                     __ATOMIC_RELEASE);

    RETURNFUNC(RIG_OK);
}

/**
 * \brief Stop multicast publisher
 *
 * Stop multicast publisher
 *
 * \return RIG_OK or < 0 if error
 */
int network_multicast_publisher_stop(RIG *rig)
{
    struct rig_state *rs = STATE(rig);
    multicast_publisher_priv_data *mcast_publisher_priv;

    ENTERFUNC;

    mcast_publisher_priv = multicast_publisher_ready(rig);

    if (mcast_publisher_priv == NULL)
    {
        RETURNFUNC(RIG_OK);
    }

    /* Only now: with no publisher in the rig state the flag can belong to
     * one that is being started */
    __atomic_store_n(&rs->multicast_publisher_run, 0, __ATOMIC_RELEASE);

    if (mcast_publisher_priv->thread_id != 0)
    {
        int err = pthread_join(mcast_publisher_priv->thread_id, NULL);

        if (err)
        {
            rig_debug(RIG_DEBUG_ERR, "%s(%d): pthread_join error %s\n", __FILE__, __LINE__,
                      strerror(errno));
            // just ignore it
        }

        mcast_publisher_priv->thread_id = 0;
    }

    multicast_publisher_close_to_writers(mcast_publisher_priv);
    multicast_publisher_close_data_pipe(mcast_publisher_priv);

    if (mcast_publisher_priv->args.socket_fd >= 0)
    {
        network_close_socket(mcast_publisher_priv->args.socket_fd);
        mcast_publisher_priv->args.socket_fd = -1;
    }

    /* In the rig state until here, so that a start is refused while the
     * thread of this one still runs.  Under the lock: a thread that looks
     * for the publisher finds either none or one that is not freed yet */
    pthread_mutex_lock(&multicast_publisher_writers_lock);
    __atomic_store_n(&rs->multicast_publisher_priv_data, NULL,
                     __ATOMIC_RELEASE);
    pthread_mutex_unlock(&multicast_publisher_writers_lock);
    free(mcast_publisher_priv);
    /* the reference network_multicast_publisher_start() took */
    network_deinit();

    RETURNFUNC(RIG_OK);
}


/**
 * \brief Start multicast receiver
 *
 * Start multicast receiver.
 *
 * \param multicast_addr UDP address
 * \param multicast_port UDP socket port
 * \return RIG_OK or < 0 if error
 */
int network_multicast_receiver_start(RIG *rig, const char *multicast_addr,
                                     int multicast_port)
{
    struct rig_state *rs = STATE(rig);
    multicast_receiver_priv_data *mcast_receiver_priv;
    int socket_fd;
    int status;

    ENTERFUNC;

    if (rs->multicast_receiver_priv_data != NULL)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d): multicast receiver already running\n",
                  __FILE__,
                  __LINE__);
        RETURNFUNC(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): multicast receiver address=%s, port=%d\n",
              __FILE__,
              __LINE__,
              multicast_addr, multicast_port);

    if (multicast_addr == NULL || strcmp(multicast_addr, "0.0.0.0") == 0)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s(%d): not starting multicast receiver\n",
                  __FILE__, __LINE__);
        RETURNFUNC(RIG_OK);
    }

    status = network_init();

    if (status != RIG_OK)
    {
        RETURNFUNC(status);
    }

    socket_fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (socket_fd < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error opening new UDP socket: %s", __func__,
                  strerror(errno));
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

    // Enable non-blocking mode
    u_long mode = 1;
#ifdef __MINGW32__

    if (ioctlsocket(socket_fd, FIONBIO, &mode) == SOCKET_ERROR)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling non-blocking mode for socket: %s",
                  __func__,
                  strerror(errno));
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

#else

    if (ioctl(socket_fd, FIONBIO, &mode) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: error enabling non-blocking mode for socket: %s",
                  __func__,
                  strerror(errno));
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EIO);
    }

#endif

    rs->multicast_receiver_priv_data = calloc(1,
                                       sizeof(multicast_receiver_priv_data));

    if (rs->multicast_receiver_priv_data == NULL)
    {
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_ENOMEM);
    }

    mcast_receiver_priv = (multicast_receiver_priv_data *)
                          rs->multicast_receiver_priv_data;
    mcast_receiver_priv->args.socket_fd = socket_fd;
    mcast_receiver_priv->args.multicast_addr = multicast_addr;
    mcast_receiver_priv->args.multicast_port = multicast_port;
    mcast_receiver_priv->args.rig = rig;

    /* An immediate stop must win even if the receiver has not run yet. */
    __atomic_store_n(&rs->multicast_receiver_run, 1, __ATOMIC_RELEASE);
    int err = pthread_create(&mcast_receiver_priv->thread_id, NULL,
                             multicast_receiver,
                             &mcast_receiver_priv->args);

    if (err)
    {
        rig_debug(RIG_DEBUG_ERR, "%s(%d) pthread_create error %s\n", __FILE__, __LINE__,
                  strerror(errno));
        __atomic_store_n(&rs->multicast_receiver_run, 0, __ATOMIC_RELEASE);
        free(mcast_receiver_priv);
        rs->multicast_receiver_priv_data = NULL;
        network_close_socket(socket_fd);
        network_deinit();
        RETURNFUNC(-RIG_EINTERNAL);
    }

    RETURNFUNC(RIG_OK);
}

/**
 * \brief Stop multicast receiver
 *
 * Stop multicast receiver
 *
 * \return RIG_OK or < 0 if error
 */
int network_multicast_receiver_stop(RIG *rig)
{
    struct rig_state *rs = STATE(rig);
    multicast_receiver_priv_data *mcast_receiver_priv;

    ENTERFUNC;

    __atomic_store_n(&rs->multicast_receiver_run, 0, __ATOMIC_RELEASE);

    mcast_receiver_priv = (multicast_receiver_priv_data *)
                          rs->multicast_receiver_priv_data;

    if (mcast_receiver_priv == NULL)
    {
        RETURNFUNC(RIG_OK);
    }

    /* The nonblocking receiver checks the flag on each select timeout.
     * Keep its descriptor reserved until it can no longer use it. */
    if (mcast_receiver_priv->thread_id != 0)
    {
        int err = pthread_join(mcast_receiver_priv->thread_id, NULL);

        if (err)
        {
            rig_debug(RIG_DEBUG_ERR, "%s(%d): pthread_join error %s\n", __FILE__, __LINE__,
                      strerror(errno));
            // just ignore it
        }

        mcast_receiver_priv->thread_id = 0;
    }

    if (mcast_receiver_priv->args.socket_fd >= 0)
    {
        network_close_socket(mcast_receiver_priv->args.socket_fd);
        mcast_receiver_priv->args.socket_fd = -1;
    }

    free(rs->multicast_receiver_priv_data);
    rs->multicast_receiver_priv_data = NULL;
    /* the reference network_multicast_receiver_start() took */
    network_deinit();

    RETURNFUNC(RIG_OK);
}

/** @} */
