/* Four-register Icom CI-V peer. SPDX-License-Identifier: LGPL-2.1-or-later */

#include <string.h>

#include "testicomdual.h"
#include "testicomsock.h"

struct channel
{
    unsigned char freq[5];
    unsigned char mode;
    unsigned char width;
};

void *run_dual_peer(void *arg)
{
    struct dual_peer *peer = arg;
    struct channel registers[2][2] =
    {
        {   { { 0, 0, 0x10, 0x45, 0x01 }, 0x01, 0x28 },
            { { 0, 0, 0x20, 0x45, 0x01 }, 0x00, 0x25 }
        },
        {   { { 0, 0, 0x10, 0x35, 0x04 }, 0x03, 0x09 },
            { { 0, 0, 0x20, 0x35, 0x04 }, 0x07, 0x07 }
        }
    };
    struct channel *channels[2] = { registers[0], registers[1] };
    struct channel memory = { { 0, 0, 0x45, 0x45, 0x01 }, 0x05, 0 };
    unsigned char frame[512];
    size_t length;
    int satmode = 0;
    int split = 0;
    int ptt = 0;

    while (read_frame(peer->fd, frame, sizeof(frame), &length) == 0)
    {
        unsigned char reply[16] = { 0xfe, 0xfe, 0, 0, 0xfa };
        size_t count = 1;
        int band = peer->band;
        struct channel *channel = peer->memory ? &memory :
                                      &channels[band][peer->letter[band]];

        if (length < 6 || frame[0] != 0xfe || frame[1] != 0xfe) { continue; }

        reply[2] = frame[3];
        reply[3] = frame[2];

        switch (frame[4])
        {
        case 0x07:
            if (length != 7) { break; }

            if (frame[5] == 0xd2)
            {
                peer->band_queries++;

                if (peer->legacy) { break; }

                reply[4] = 0x07;
                reply[5] = 0xd2;
                reply[6] = peer->fault == DUAL_BAD_BAND ? 2 : band;
                count = 3;
            }
            else if (ptt)
            {
                peer->invalid_target = 1;
            }
            else if (frame[5] == 0xb0)
            {
                struct channel *main = channels[0];
                int letter = peer->letter[0];
                channels[0] = channels[1];
                channels[1] = main;
                peer->letter[0] = peer->letter[1];
                peer->letter[1] = letter;
                peer->exchanges++;
                reply[4] = 0xfb;
            }
            else if (frame[5] == 0xd0 || frame[5] == 0xd1)
            {
                peer->band_selections++;

                if (frame[5] == 0xd0 && peer->fault == DUAL_REFUSE_MAIN) { break; }

                peer->band = frame[5] - 0xd0;
                reply[4] = 0xfb;
            }
            else if (frame[5] <= 1 && !satmode)
            {
                peer->letter_selections++;
                peer->letter[band] = frame[5];
                peer->memory = 0;
                reply[4] = 0xfb;
            }

            break;

        case 0x25:
        case 0x26:

            /* Selected/unselected addressing works only on Main. */
            if (peer->legacy || satmode || band || length != 7 || frame[5] > 1)
            {
                peer->invalid_target = 1;
                break;
            }

            channel = &channels[0][peer->letter[0] ^ frame[5]];
            reply[4] = frame[4];
            reply[5] = frame[5];

            if (frame[4] == 0x25)
            {
                peer->freq_reads++;
                memcpy(reply + 6, channel->freq, 5);
                count = 7;
            }
            else
            {
                reply[6] = channel->mode;
                reply[7] = 0;
                reply[8] = 1;
                count = 5;
            }

            break;

        case 0x03:
            peer->freq_reads++;
            reply[4] = 0x03;
            memcpy(reply + 5, channel->freq, 5);
            count = 6;
            break;

        case 0x04:
            if (peer->fault == DUAL_REFUSE_MODE) { break; }

            reply[4] = 0x04;
            reply[5] = channel->mode;
            reply[6] = 1;
            count = 3;
            break;

        case 0x05:

            /* The other receiver already owns the other band. */
            if (length != 11 || frame[9] != channel->freq[4]
                    || peer->fault == DUAL_REFUSE_FREQ) { break; }

            memcpy(channel->freq, frame + 5, 5);
            reply[4] = 0xfb;
            break;

        case 0x06:
            if (peer->fault == DUAL_REFUSE_MODE) { break; }

            if (length != 7 && length != 8) { break; }

            channel->mode = frame[5];
            reply[4] = 0xfb;
            break;

        case 0x0f:
            if (length == 7 && frame[5] <= 1)
            {
                split = frame[5];
                reply[4] = 0xfb;
            }
            else if (length == 6)
            {
                reply[4] = 0x0f;
                reply[5] = split;
                count = 2;
            }

            break;

        case 0x18:
            reply[4] = frame[4];
            reply[5] = 1;
            count = 2;
            break;

        case 0x1c:
            if (length == 8 && frame[5] == 0)
            {
                ptt = frame[6];
                reply[4] = 0xfb;
            }
            else if (length == 7 && frame[5] == 0x03 && ptt
                     && peer->fault != DUAL_REFUSE_TX_FREQ)
            {
                channel = satmode ? &channels[1][peer->letter[1]] :
                          &channels[band][peer->letter[band] ^ split];
                reply[4] = 0x1c;
                reply[5] = 0x03;
                memcpy(reply + 6, channel->freq, 5);
                count = peer->fault == DUAL_SHORT_TX_FREQ ? 6 : 7;
            }

            break;

        case 0x28:
            if (length == 8 && frame[5] == 0)
            {
                peer->voice_on_b = !band && peer->letter[band];
                reply[4] = 0xfb;
            }

            break;

        case 0x19:
        case 0x16:
        case 0x1a:
            if (length < 7) { break; }

            if (length > 7)
            {
                if (frame[4] == 0x16 && frame[5] == 0x5a) { satmode = frame[6]; }
                else if (frame[4] == 0x1a && frame[5] == 0x03) { channel->width = frame[6]; }
                else if (frame[4] != 0x1a || frame[5] != 0x06) { break; }

                reply[4] = 0xfb;
                break;
            }

            if (frame[4] == 0x19 && frame[5] == 0x00) { reply[6] = frame[2]; }
            else if (frame[4] == 0x16 && frame[5] == 0x5a) { reply[6] = satmode; }
            else if (frame[4] == 0x16 && frame[5] == 0x59) { reply[6] = 0; }
            else if (frame[4] == 0x1a && frame[5] == 0x03) { reply[6] = channel->width; }
            else if (frame[4] == 0x1a && frame[5] == 0x06) { reply[6] = 0; }
            else if (frame[4] == 0x1a && frame[5] == 0x07) { reply[6] = satmode; }
            else { break; }

            reply[4] = frame[4];
            reply[5] = frame[5];
            count = 3;
            break;
        }

        reply[4 + count] = 0xfd;

        if (write_all(peer->fd, reply, 5 + count) != 0) { break; }
    }

    return NULL;
}
