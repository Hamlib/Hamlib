/*
 * Hamlib PSTRotator backend tests, run over loopback UDP.
 *
 * The backend listens on UDP port 12001 for position reports.  Reports from
 * the host the command socket is connected to update the position; reports
 * from any other address are dropped and counted.  A report that fills the
 * receive buffer is read and applied.  An open
 * that fails before its receiver thread starts still closes cleanly.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include <stdio.h>
#include <stdlib.h>

#define TEST_MSG(...) fprintf(stderr, __VA_ARGS__)
#define TEST_CHECK_(condition, ...) do { \
        if (!(condition)) { \
            fprintf(stderr, "%s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__); \
            fputc('\n', stderr); \
            exit(EXIT_FAILURE); \
        } \
    } while (0)
#define TEST_CHECK(condition) TEST_CHECK_(condition, "%s", #condition)
#define TEST_ASSERT(condition) TEST_CHECK(condition)

#ifdef _WIN32

int main(void)
{
    TEST_MSG("these tests bind loopback addresses other than 127.0.0.1");
    return EXIT_SUCCESS;
}

#else

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hamlib/rotator.h"
#include "hamlib/rot_state.h"
#include "misc.h"
#include "rot_pstrotator.h"

/* Fixed in the backend: PSTRotator replies to its control port + 1. */
#define PSTROTATOR_REPLY_PORT 12001

/* send_report() results */
#define REPORT_SENT 0
#define REPORT_SOURCE_UNUSABLE -1   /* the source address cannot be bound here */
#define REPORT_SEND_FAILED -2

static ROT *open_pstrotator(void)
{
    ROT *rot = rot_init(ROT_MODEL_PSTROTATOR);

    if (rot == NULL)
    {
        return NULL;
    }

    rot_set_conf(rot, rot_token_lookup(rot, "rot_pathname"), "127.0.0.1:12000");

    if (rot_open(rot) != RIG_OK)
    {
        rot_cleanup(rot);
        return NULL;
    }

    return rot;
}

/* Sends msg to the backend's loopback listener from source. */
static int send_report(const char *source, const void *msg, size_t len)
{
    struct sockaddr_in from = { 0 };
    struct sockaddr_in to = { 0 };
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    int rc;

    if (sock < 0)
    {
        return REPORT_SEND_FAILED;
    }

    from.sin_family = AF_INET;
    inet_pton(AF_INET, source, &from.sin_addr);
    to.sin_family = AF_INET;
    to.sin_port = htons(PSTROTATOR_REPLY_PORT);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(sock, (struct sockaddr *)&from, sizeof(from)) != 0)
    {
        rc = REPORT_SOURCE_UNUSABLE;
    }
    else if (sendto(sock, msg, len, 0, (struct sockaddr *)&to, sizeof(to))
             != (ssize_t) len)
    {
        rc = REPORT_SEND_FAILED;
    }
    else
    {
        rc = REPORT_SENT;
    }

    close(sock);
    return rc;
}

static int can_send_to_loopback(const char *source)
{
    struct sockaddr_in source_addr = { 0 };
    struct sockaddr_in listener_addr = { 0 };
    struct sockaddr_in from = { 0 };
    struct in_addr source_ip;
    socklen_t listener_len = sizeof(listener_addr);
    socklen_t from_len = sizeof(from);
    struct timeval timeout = { .tv_sec = 1 };
    fd_set readable;
    char received;
    int listener = socket(AF_INET, SOCK_DGRAM, 0);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    int ok = 0;

    if (listener < 0 || sender < 0)
    {
        if (listener >= 0) { close(listener); }
        if (sender >= 0) { close(sender); }
        return 0;
    }

    source_addr.sin_family = AF_INET;
    inet_pton(AF_INET, source, &source_addr.sin_addr);
    source_ip = source_addr.sin_addr;
    listener_addr.sin_family = AF_INET;

    if (bind(listener, (struct sockaddr *)&listener_addr,
             sizeof(listener_addr)) == 0
            && getsockname(listener, (struct sockaddr *)&listener_addr,
                           &listener_len) == 0
            && bind(sender, (struct sockaddr *)&source_addr,
                    sizeof(source_addr)) == 0)
    {
        source_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        source_addr.sin_port = listener_addr.sin_port;

        if (sendto(sender, "x", 1, 0, (struct sockaddr *)&source_addr,
                   sizeof(source_addr)) == 1)
        {
            FD_ZERO(&readable);
            FD_SET(listener, &readable);

            if (select(listener + 1, &readable, NULL, NULL, &timeout) == 1)
            {
                ok = recvfrom(listener, &received, 1, 0,
                              (struct sockaddr *)&from, &from_len) == 1
                     && received == 'x'
                     && from.sin_addr.s_addr == source_ip.s_addr;
            }
        }
    }

    close(sender);
    close(listener);
    return ok;
}

/* Finds a local IPv4 address other than 127.0.0.1 that reports can be sent
 * from: 127.0.0.2 where the whole loopback block is configured (Linux), else
 * the address of any other interface that is up and running and not a
 * point-to-point link such as a VPN tunnel.  Returns 0 if there is none. */
static int find_other_source(char *source, size_t source_len)
{
    struct ifaddrs *addrs;
    struct ifaddrs *ifa;
    int found = 0;

    if (can_send_to_loopback("127.0.0.2"))
    {
        snprintf(source, source_len, "127.0.0.2");
        return 1;
    }

    if (getifaddrs(&addrs) != 0)
    {
        return 0;
    }

    for (ifa = addrs; ifa != NULL && !found; ifa = ifa->ifa_next)
    {
        const unsigned int usable = IFF_UP | IFF_RUNNING;
        const struct sockaddr_in *sin;

        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET
                || (ifa->ifa_flags & usable) != usable
                || (ifa->ifa_flags & IFF_POINTOPOINT))
        {
            continue;
        }

        sin = (const struct sockaddr_in *)ifa->ifa_addr;

        if (sin->sin_addr.s_addr == htonl(INADDR_ANY))
        {
            continue;
        }

        inet_ntop(AF_INET, &sin->sin_addr, source, (socklen_t) source_len);
        found = strcmp(source, "127.0.0.1") != 0
                && can_send_to_loopback(source);
    }

    freeifaddrs(addrs);
    return found;
}

static unsigned long dropped_reports(ROT *rot)
{
    const struct pstrotator_rot_priv_data *priv = ROTSTATE(rot)->priv;

    return __atomic_load_n(&priv->dropped_reports, __ATOMIC_ACQUIRE);
}

static int wait_for_dropped_reports(ROT *rot, unsigned long expected)
{
    for (int i = 0; i < 300; i++)
    {
        if (dropped_reports(rot) == expected)
        {
            return 1;
        }

        hl_usleep(10 * 1000);
    }

    TEST_MSG("%lu reports dropped, expected %lu", dropped_reports(rot), expected);
    return 0;
}

static int wait_for_azimuth(ROT *rot, azimuth_t expected)
{
    azimuth_t az = -1;
    elevation_t el;

    for (int i = 0; i < 300; i++)
    {
        if (rot_get_position(rot, &az, &el) == RIG_OK && az == expected)
        {
            return 1;
        }

        hl_usleep(10 * 1000);
    }

    TEST_MSG("azimuth %.1f, expected %.1f", az, expected);
    return 0;
}

static void test_report_from_pstrotator_updates_position(void)
{
    ROT *rot = open_pstrotator();

    TEST_ASSERT(rot != NULL);
    TEST_ASSERT(send_report("127.0.0.1", "AZ:123", 6) == REPORT_SENT);
    TEST_CHECK(wait_for_azimuth(rot, 123));
    TEST_CHECK(dropped_reports(rot) == 0);
    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

static void test_report_from_another_host_is_dropped(void)
{
    char other[INET_ADDRSTRLEN];
    ROT *rot = open_pstrotator();
    azimuth_t az;
    elevation_t el;

    TEST_ASSERT(rot != NULL);
    TEST_ASSERT(send_report("127.0.0.1", "AZ:10", 5) == REPORT_SENT);
    TEST_ASSERT(wait_for_azimuth(rot, 10));

    if (!find_other_source(other, sizeof(other)))
    {
        TEST_MSG("no second local IPv4 address on this host; check skipped");
    }
    else
    {
        TEST_ASSERT(send_report(other, "AZ:200", 6) == REPORT_SENT);
        /* The receiver publishes the drop once it is done with the report,
         * so once the count shows, the azimuth is what the report left. */
        TEST_CHECK(wait_for_dropped_reports(rot, 1));
        TEST_CHECK(rot_get_position(rot, &az, &el) == RIG_OK);
        TEST_CHECK_(az == 10, "azimuth from %s was applied (az %.1f)", other, az);
    }

    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

/* The final byte completes the azimuth in a 256-byte report. */
static void test_report_filling_the_buffer_is_applied(void)
{
    char full[256];
    ROT *rot = open_pstrotator();

    TEST_ASSERT(rot != NULL);
    memset(full, ' ', sizeof(full));
    memcpy(full, "AZ:", 3);
    full[sizeof(full) - 2] = '3';
    full[sizeof(full) - 1] = '0';
    TEST_ASSERT(send_report("127.0.0.1", full, sizeof(full)) == REPORT_SENT);
    TEST_CHECK(wait_for_azimuth(rot, 30));
    TEST_CHECK(dropped_reports(rot) == 0);
    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

/* With the reply port taken, the backend's open fails after the rotator
 * port is already open, so rot_open() leaves the rotator open; the close
 * that follows finds no receiver thread and must not touch one. */
static void test_close_after_the_reply_port_was_taken(void)
{
    struct sockaddr_in addr = { 0 };
    int taken = socket(AF_INET, SOCK_DGRAM, 0);
    ROT *rot = rot_init(ROT_MODEL_PSTROTATOR);

    TEST_ASSERT(taken >= 0);
    TEST_ASSERT(rot != NULL);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PSTROTATOR_REPLY_PORT);
    TEST_ASSERT(bind(taken, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    rot_set_conf(rot, rot_token_lookup(rot, "rot_pathname"), "127.0.0.1:12000");
    TEST_CHECK(rot_open(rot) == -RIG_EINTERNAL);
    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
    close(taken);
}

int main(void)
{
    test_report_from_pstrotator_updates_position();
    test_report_from_another_host_is_dropped();
    test_report_filling_the_buffer_is_applied();
    test_close_after_the_reply_port_was_taken();
    return EXIT_SUCCESS;
}

#endif
