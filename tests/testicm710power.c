/* Check the RF power values the IC-M710 backend sends with TXP. */

#ifdef _WIN32

int main(void)
{
    return 77;
}

#else

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"

struct radio
{
    int fd;
    char command[64];
};

/* Read one command and echo it back, as the radio does. */
static void *run_radio(void *arg)
{
    struct radio *radio = arg;
    size_t used = 0;

    while (used < sizeof(radio->command) - 1
            && read(radio->fd, radio->command + used, 1) == 1
            && radio->command[used++] != '\n')
    {
    }

    if (write(radio->fd, radio->command, used) != (ssize_t)used)
    {
        radio->command[0] = '\0';
    }

    return NULL;
}

static int run_case(RIG *rig, float power, int level)
{
    int sockets[2];
    pthread_t thread;
    char expected[16];
    value_t val = { .f = power };
    int result;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) { return 1; }

    struct radio radio = { .fd = sockets[1] };

    if (pthread_create(&thread, NULL, run_radio, &radio) != 0) { return 1; }

    RIGPORT(rig)->fd = sockets[0];
    result = rig->caps->set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER, val);
    shutdown(sockets[0], SHUT_WR);
    pthread_join(thread, NULL);
    RIGPORT(rig)->fd = -1;
    close(sockets[0]);
    close(sockets[1]);

    snprintf(expected, sizeof(expected), ",TXP,%d*", level);

    if (result == RIG_OK)
    {
        result = rig->caps->get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER, &val);
    }

    if (result != RIG_OK || !strstr(radio.command, expected)
            || (int)(val.f * 3 + 0.5f) != level)
    {
        fprintf(stderr, "power %g: expected TXP %d, got result %d and %s\n",
                power, level, result, radio.command);
        return 1;
    }

    return 0;
}

int main(void)
{
    rig_set_debug_level(RIG_DEBUG_NONE);

    RIG *rig = rig_init(RIG_MODEL_IC_M710);
    int result = 0;

    if (!rig) { return 1; }

    result |= run_case(rig, 0.0f, 1);
    result |= run_case(rig, 0.33f, 1);
    result |= run_case(rig, 0.67f, 2);
    result |= run_case(rig, 1.0f, 3);

    rig_cleanup(rig);
    return result;
}

#endif
