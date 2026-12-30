/* Generic key=value argument parser for Hamlib daemon command protocols. */

#ifndef HAMLIB_KVPARSE_H
#define HAMLIB_KVPARSE_H

#include <stdio.h>

/* Key=value pair parsed from command arguments. */
struct hamlib_kv_pair
{
    char key[64];
    char value[512];
};

/* Parse key=value arguments from remaining input on the current line.
 * Reads whitespace-separated key=value tokens from fin until newline/EOF.
 * Returns the pair count or -1 for a missing '=', embedded NUL or oversized
 * field. At capacity or on malformed input the rest of the line is unread.
 * Check ferror(fin) before using the result. */
int hamlib_parse_kv_args(FILE *fin, struct hamlib_kv_pair *pairs,
                         int max_pairs);

#endif /* HAMLIB_KVPARSE_H */
