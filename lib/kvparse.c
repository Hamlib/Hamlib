/* Generic key=value argument parser for Hamlib daemon command protocols. */

#include "kvparse.h"
#include <ctype.h>
#include <string.h>


int hamlib_parse_kv_args(FILE *fin, struct hamlib_kv_pair *pairs,
                         int max_pairs)
{
    int count = 0;
    int ch;

    while (count < max_pairs
            && (ch = fgetc(fin)) != EOF && ch != '\n' && ch != '\r')
    {
        char buf[sizeof(pairs[0].key) + sizeof(pairs[0].value)];
        size_t len = 0;
        char *eq;

        if (isspace((unsigned char)ch))
        {
            continue;
        }

        do
        {
            if (ch == '\0' || len == sizeof(buf) - 1)
            {
                return -1;
            }

            buf[len++] = (char)ch;
            ch = fgetc(fin);
        }
        while (ch != EOF && !isspace((unsigned char)ch));

        /* The caller drains to the line ending on error or at capacity. */
        if (ch != EOF && ungetc(ch, fin) == EOF)
        {
            return -1;
        }

        buf[len] = '\0';
        eq = strchr(buf, '=');

        if (!eq)
        {
            return -1;
        }

        *eq = '\0';

        if (strlen(buf) >= sizeof(pairs[0].key)
                || strlen(eq + 1) >= sizeof(pairs[0].value))
        {
            return -1;
        }

        strcpy(pairs[count].key, buf);
        strcpy(pairs[count].value, eq + 1);
        count++;
    }

    return count;
}
