/*
 * Hamlib PSTRotator backend tests, run over loopback UDP.
 *
 * The backend listens on UDP port 12001 for position reports.  Reports from
 * the configured PSTRotator address update the position; reports from any
 * other address are dropped.  A report that fills the receive buffer is read
 * safely, and later reports still arrive.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#ifdef _WIN32

static void test_requires_posix_host(void)
{
    TEST_MSG("these tests bind loopback addresses other than 127.0.0.1");
}

TEST_LIST =
{
    { "requires_posix_host", test_requires_posix_host },
    { NULL, NULL }
};

#else

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hamlib/rotator.h"
#include "hamlib/rot_state.h"
#include "misc.h"

/* Fixed in the backend: PSTRotator replies to its control port + 1. */
#define PSTROTATOR_REPLY_PORT 12001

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

/* Returns 0, or -1 if the source address cannot be bound on this host. */
static int send_report(const char *source, const void *msg, size_t len)
{
    struct sockaddr_in from = { 0 };
    struct sockaddr_in to = { 0 };
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    int rc = -1;

    if (sock < 0)
    {
        return -1;
    }

    from.sin_family = AF_INET;
    inet_pton(AF_INET, source, &from.sin_addr);
    to.sin_family = AF_INET;
    to.sin_port = htons(PSTROTATOR_REPLY_PORT);
    inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);

    if (bind(sock, (struct sockaddr *)&from, sizeof(from)) == 0
            && sendto(sock, msg, len, 0, (struct sockaddr *)&to, sizeof(to))
            == (ssize_t) len)
    {
        rc = 0;
    }

    close(sock);
    return rc;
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

static int wait_for_elevation(ROT *rot, elevation_t expected)
{
    azimuth_t az;
    elevation_t el = -1;

    for (int i = 0; i < 300; i++)
    {
        if (rot_get_position(rot, &az, &el) == RIG_OK && el == expected)
        {
            return 1;
        }

        hl_usleep(10 * 1000);
    }

    TEST_MSG("elevation %.1f, expected %.1f", el, expected);
    return 0;
}

static void test_report_from_pstrotator_updates_position(void)
{
    ROT *rot = open_pstrotator();

    TEST_ASSERT(rot != NULL);
    TEST_ASSERT(send_report("127.0.0.1", "AZ:123", 6) == 0);
    TEST_CHECK(wait_for_azimuth(rot, 123));
    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

static void test_report_from_another_host_is_dropped(void)
{
    ROT *rot = open_pstrotator();
    azimuth_t az;
    elevation_t el;

    TEST_ASSERT(rot != NULL);
    TEST_ASSERT(send_report("127.0.0.1", "AZ:10", 5) == 0);
    TEST_ASSERT(wait_for_azimuth(rot, 10));

    if (send_report("127.0.0.2", "AZ:200", 6) != 0)
    {
        TEST_MSG("127.0.0.2 is not usable on this host; check skipped");
    }
    else
    {
        /* Reports are handled in order, so once the elevation shows, the
         * azimuth report before it has been handled too. */
        TEST_ASSERT(send_report("127.0.0.1", "EL:5", 4) == 0);
        TEST_CHECK(wait_for_elevation(rot, 5));
        TEST_CHECK(rot_get_position(rot, &az, &el) == RIG_OK);
        TEST_CHECK_(az == 10, "azimuth from 127.0.0.2 was dropped (az %.1f)", az);
    }

    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

static void test_report_filling_the_buffer_is_read_safely(void)
{
    char full[256];
    ROT *rot = open_pstrotator();

    TEST_ASSERT(rot != NULL);
    memset(full, 'A', sizeof(full));
    TEST_ASSERT(send_report("127.0.0.1", full, sizeof(full)) == 0);
    TEST_ASSERT(send_report("127.0.0.1", "AZ:30", 5) == 0);
    TEST_CHECK(wait_for_azimuth(rot, 30));
    TEST_CHECK(rot_close(rot) == RIG_OK);
    rot_cleanup(rot);
}

TEST_LIST =
{
    { "report_from_pstrotator_updates_position",
      test_report_from_pstrotator_updates_position },
    { "report_from_another_host_is_dropped",
      test_report_from_another_host_is_dropped },
    { "report_filling_the_buffer_is_read_safely",
      test_report_filling_the_buffer_is_read_safely },
    { NULL, NULL }
};

#endif
