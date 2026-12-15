/* Hamlib elapsed time tests
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <stdio.h>
#include <time.h>

#include "misc.h"

int main(void)
{
    struct timespec before = {0}, after;
    double age = elapsed_ms(&before, HAMLIB_ELAPSED_GET);

    if (age != 1000000 || before.tv_sec == 0)
    {
        fprintf(stderr, "an unset timer should initialize and report stale\n");
        return 1;
    }

    const time_t second = before.tv_sec - 1;
    struct timespec start = { .tv_sec = second, .tv_nsec = 0 };
    age = elapsed_ms(&start, HAMLIB_ELAPSED_GET);
    elapsed_ms(&after, HAMLIB_ELAPSED_SET);

    double earliest = 1000.0 + before.tv_nsec / 1e6;
    double latest = difftime(after.tv_sec, second) * 1000.0 + after.tv_nsec / 1e6;

    if (start.tv_sec != second || start.tv_nsec != 0)
    {
        fprintf(stderr, "GET overwrote a whole-second start time\n");
        return 1;
    }

    if (!(age >= earliest && age <= latest))
    {
        fprintf(stderr, "elapsed %.6f ms outside [%.6f, %.6f]\n",
                age, earliest, latest);
        return 1;
    }

    return 0;
}
