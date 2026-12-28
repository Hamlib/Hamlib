/* Four-register Icom CI-V peer. SPDX-License-Identifier: LGPL-2.1-or-later */

#include <string.h>

#include "testicomdual.h"
#include "testicomsock.h"
#include "misc.h"

#ifndef _WIN32
#include <netinet/in.h>
#include <sys/select.h>
#endif

struct dual_channel
{
    unsigned char freq[5];
    unsigned char mode;
    unsigned char width;
    unsigned char data;
    unsigned char filter;
};

/* A real rig_open() connects to this listener. Tests that only exercise
 * operations on an open rig can use a socket pair instead. */
int dual_listen(struct dual_peer *peer)
{
    struct sockaddr_in address = { 0 };
#ifdef _WIN32
    int len = sizeof(address);
#else
    socklen_t len = sizeof(address);
#endif
    int fd = (int) socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (fd < 0) { return -1; }

#ifndef _WIN32

    if (fd >= FD_SETSIZE)
    {
        close_test_socket(fd);
        return -1;
    }

#endif
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(fd, (struct sockaddr *)&address, len) != 0
            || listen(fd, 1) != 0
            || getsockname(fd, (struct sockaddr *)&address, &len) != 0)
    {
        close_test_socket(fd);
        return -1;
    }

    peer->fd = -1;
    peer->listener = fd;
    return ntohs(address.sin_port);
}

static void record_registers(struct dual_peer *peer,
                             struct dual_channel *channels[2])
{
    for (int band = 0; band < 2; band++)
    {
        for (int letter = 0; letter < 2; letter++)
        {
            peer->freq[band][letter] = (int)from_bcd(channels[band][letter].freq, 10);
            peer->mode[band][letter] = channels[band][letter].mode;
            peer->data[band][letter] = channels[band][letter].data;
            peer->filter[band][letter] = channels[band][letter].filter;
        }
    }
}

static void exchange_bands(struct dual_peer *peer,
                           struct dual_channel *channels[2], int *sub_split)
{
    struct dual_channel *main = channels[0];
    int letter = peer->letter[0];
    int split = peer->split;
    channels[0] = channels[1];
    channels[1] = main;
    peer->letter[0] = peer->letter[1];
    peer->letter[1] = letter;
    peer->split = *sub_split;
    *sub_split = split;
    record_registers(peer, channels);
}

static void serve(struct dual_peer *peer)
{
    struct dual_channel registers[2][2] =
    {
        {   { { 0, 0, 0x10, 0x45, 0x01 }, 0x01, 0x28, 0, 1 },
            { { 0, 0, 0x20, 0x45, 0x01 }, 0x00, 0x25, 0, 1 }
        },
        {   { { 0, 0, 0x10, 0x35, 0x04 }, 0x03, 0x09, 0, 1 },
            { { 0, 0, 0x20, 0x35, 0x04 }, 0x07, 0x07, 0, 1 }
        }
    };
    struct dual_channel *channels[2] = { registers[0], registers[1] };
    struct dual_channel satellite[2] =
    {
        { { 0, 0, 0x90, 0x45, 0x01 }, 0x00, 0x25, 0, 1 },
        { { 0, 0, 0x90, 0x35, 0x04 }, 0x01, 0x28, 0, 1 }
    };
    int sub_split = 0;
    struct dual_channel memory[2] =
    {
        { { 0, 0, 0x45, 0x45, 0x01 }, 0x05, 0, 0, 1 },
        { { 0, 0, 0x45, 0x35, 0x04 }, 0x05, 0, 0, 1 }
    };
    unsigned char frame[512];
    size_t length;

    record_registers(peer, channels);

    while (read_frame(peer->fd, frame, sizeof(frame), &length) == 0)
    {
        unsigned char reply[16] = { 0xfe, 0xfe, 0, 0, 0xfa };
        size_t count = 1;
        int band = peer->band;

        if (peer->fault == DUAL_SWITCH_AT_MODE && length == 8 && frame[4] == 6)
        {
            peer->band = band = !band;
            peer->injected++;
        }

        struct dual_channel *channel = peer->memory[band] ? &memory[band] :
                                           &channels[band][peer->letter[band]];

        if (peer->satmode) { channel = &satellite[band]; }

        if (length < 6 || frame[0] != 0xfe || frame[1] != 0xfe) { continue; }

        peer->requests++;

        if (peer->fault == DUAL_UNPLUGGED) { continue; }

        reply[2] = frame[3];
        reply[3] = frame[2];

        switch (frame[4])
        {
        case 0x07:
            if (length == 6)
            {
                peer->letter_selections++;
                peer->memory[band] = 0;
                peer->scanning = 0;
                reply[4] = 0xfb;
                break;
            }

            if (length != 7) { break; }

            if (frame[5] == 0xd2)
            {
                peer->band_queries++;

                reply[4] = 0x07;
                reply[5] = 0xd2;
                reply[6] = peer->fault == DUAL_BAD_BAND ? 2 : band;
                count = 3;
            }
            else if (frame[5] == 0xa0)
            {
                int selected = peer->letter[band];
                channels[band][!selected] = channels[band][selected];
                record_registers(peer, channels);
                peer->copies[band]++;
                reply[4] = 0xfb;
            }
            else if (frame[5] == 0xb0)
            {
                if (peer->fault == DUAL_REFUSE_EXCHANGE) { break; }

                exchange_bands(peer, channels, &sub_split);
                peer->exchanges++;

                if (peer->fault == DUAL_DROP_EXCHANGE_ACK) { continue; }

                reply[4] = 0xfb;

                if (peer->fault == DUAL_BAD_EXCHANGE_ACK) { count = 2; }
            }
            else if (frame[5] == 0xd0 || frame[5] == 0xd1)
            {
                peer->band_selections++;

                if (frame[5] == 0xd0 && peer->fault == DUAL_REFUSE_MAIN) { break; }

                if (frame[5] == 0xd1 && peer->fault == DUAL_DUALWATCH_OFF) { break; }

                peer->band = frame[5] - 0xd0;

                if (!peer->band && peer->fault == DUAL_SWITCH_AFTER_MAIN)
                {
                    peer->band = 1;
                    peer->injected++;
                }

                if (peer->band && peer->fault == DUAL_DROP_SUB_ACK) { continue; }

                reply[4] = 0xfb;
            }
            else if (frame[5] == 0 || (frame[5] == 1 && !peer->satmode))
            {
                peer->letter_selections++;

                if (!peer->satmode) { peer->letter[band] = frame[5]; }

                peer->memory[band] = 0;
                peer->scanning = 0;
                reply[4] = 0xfb;
            }

            break;

        case 0x08:
            /* Select memory mode or the first program scan edge (0100). */
            if (length != 6 && !(length == 8 && frame[5] == 1 && frame[6] == 0))
            {
                break;
            }

            peer->memory_selections++;
            peer->memory[band] = 1;
            reply[4] = 0xfb;
            break;

        case 0x25:
        case 0x26:

            if (frame[5] > 1 || (length != 7 &&
                                 length != (frame[4] == 0x25 ? 12 : 10)))
            {
                peer->invalid_target = 1;
                break;
            }

            if (peer->satmode)
            {
                peer->sat_rejections++;
                break;
            }

            if (peer->memory[0] && frame[5]) { break; }

            if (peer->fault == DUAL_TOGGLE_AT_WRITE && length > 7)
            {
                peer->letter[0] = !peer->letter[0];
                peer->injected++;
            }

            channel = peer->memory[0] ? &memory[0] :
                      &channels[0][peer->letter[0] ^ frame[5]];

            if (length == 12)
            {
                if (peer->fault == DUAL_REFUSE_THEN_SWITCH)
                {
                    peer->switch_receiver = 1;
                    peer->panel_after_cmd = 0x07;
                    peer->panel_events_left = 1;
                    break;
                }

                if (frame[10] != channel->freq[4]
                        || peer->fault == DUAL_REFUSE_FREQ) { break; }

                memcpy(channel->freq, frame + 6, 5);
                record_registers(peer, channels);
                peer->freq_writes++;

                if (peer->fault == DUAL_DROP_FREQ_ACK) { continue; }

                reply[4] = 0xfb;
                break;
            }

            if (length == 10)
            {
                if (frame[7] > 1 || frame[8] < 1 || frame[8] > 3
                        || peer->fault == DUAL_REFUSE_MODE_WRITE) { break; }

                channel->mode = frame[6];
                channel->data = frame[7];
                channel->filter = frame[8];
                record_registers(peer, channels);
                peer->mode_writes++;

                if (peer->fault == DUAL_DROP_MODE_ACK) { continue; }

                reply[4] = 0xfb;
                break;
            }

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
                reply[7] = channel->data;
                reply[8] = channel->filter;
                count = 5;
            }

            break;

        case 0x03:
            peer->freq_reads++;

            if (band && peer->fault == DUAL_ASYNC)
            {
                unsigned char broadcast[] = { 0xfe, 0xfe, 0, frame[2], 1,
                                              channel->mode, 1, 0xfd
                                            };

                if (write_all(peer->fd, broadcast, sizeof(broadcast)) != 0) { return; }

                peer->injected++;
            }

            reply[4] = 0x03;

            if (peer->memory[band] && peer->fault == DUAL_BLANK_MEMORY)
            {
                reply[5] = 0xff;
                count = 2;
                break;
            }

            memcpy(reply + 5, channel->freq, 5);
            count = 6;

            if (peer->fault == DUAL_DIAL_STEP && !peer->injected)
            {
                to_bcd(channel->freq, from_bcd(channel->freq, 10) + 10, 10);
                record_registers(peer, channels);
                peer->injected++;
            }
            else if (peer->fault == DUAL_KEY_AFTER_FREQ) { peer->ptt = 1; }

            break;

        case 0x04:
            if (peer->fault == DUAL_REFUSE_MODE) { break; }

            if (peer->fault == DUAL_TUNING)
            {
                unsigned char dial[] = { 0xfe, 0xfe, 0, frame[2], 0,
                                         0, 0, 0, 0, 0, 0xfd
                                       };
                to_bcd(channel->freq, from_bcd(channel->freq, 10) + 10, 10);
                record_registers(peer, channels);
                memcpy(dial + 5, channel->freq, 5);

                if (write_all(peer->fd, dial, sizeof(dial))) { return; }

                peer->injected++;
            }

            reply[4] = 0x04;
            reply[5] = channel->mode;
            reply[6] = channel->filter;
            count = 3;
            break;

        case 0x05:

            /* The other receiver already owns the other band. */
            if (length != 11 || frame[9] != channel->freq[4]
                    || peer->fault == DUAL_REFUSE_FREQ) { break; }

            memcpy(channel->freq, frame + 5, 5);
            record_registers(peer, channels);
            peer->freq_writes++;

            if (peer->fault == DUAL_DROP_FREQ_ACK) { continue; }

            reply[4] = 0xfb;
            break;

        case 0x06:
            if (peer->fault == DUAL_REFUSE_MODE) { break; }

            if (length != 7 && length != 8) { break; }

            channel->mode = frame[5];

            if (length == 8) { channel->filter = frame[6]; }

            record_registers(peer, channels);
            peer->mode_writes++;
            reply[4] = 0xfb;
            break;

        case 0x0a:
            if (length != 6 || !peer->memory[band]) { break; }

            peer->memory_transfers++;
            reply[4] = 0xfb;
            break;

        case 0x0e:
            if (length == 7 && frame[5] == 1)
            {
                peer->scan_starts[band]++;
                peer->scanning = 1;
                reply[4] = 0xfb;
                break;
            }

            if (length != 7 || frame[5]) { break; }

            peer->scan_stops[band]++;
            peer->scanning = 0;
            reply[4] = 0xfb;
            break;

        case 0x0f:
            if (length == 7 && frame[5] <= 1 && !peer->satmode)
            {
                peer->split_writes++;

                if (peer->fault == DUAL_REFUSE_SPLIT) { break; }

                if (band)
                {
                    /* Sub acknowledges split off without changing Main. */
                    if (!frame[5]) { reply[4] = 0xfb; }

                    break;
                }

                peer->split = frame[5];

                if (peer->split && peer->fault == DUAL_DROP_SPLIT_ACK) { continue; }

                if (!peer->split && peer->fault == DUAL_DROP_SPLIT_OFF_ACK) { continue; }

                reply[4] = 0xfb;
            }
            else if (length == 6)
            {
                reply[4] = 0x0f;
                reply[5] = peer->fault == DUAL_DUPLEX ? 0x11 : band ? 0 : peer->split;
                count = 2;
            }

            break;

        case 0x28:
            if (length == 8 && frame[5] == 0 && frame[6] == 0)
            {
                reply[4] = 0xfb;
                break;
            }

            if (length != 8 || frame[5] != 0 || frame[6] != 1) { break; }

            peer->voice[band]++;

            if (peer->fault == DUAL_DROP_SEND_ACK) { continue; }

            if (peer->fault == DUAL_KEY_ON_SEND
                    || peer->fault == DUAL_BAD_PTT_AFTER_SEND) { peer->ptt = 1; }

            reply[4] = 0xfb;
            break;

        case 0x17:
            if (length == 7 && frame[5] == 0xff)
            {
                peer->morse_stops++;
                reply[4] = 0xfb;
                break;
            }

            peer->morse++;

            if (peer->fault == DUAL_BAD_SECOND_ACK && peer->morse == 2)
            {
                reply[4] = 0xfb;
                reply[5] = 0;
                count = 2;
                break;
            }

            if (peer->fault == DUAL_DROP_SEND_ACK) { continue; }

            if (peer->fault == DUAL_KEY_ON_SEND
                    || peer->fault == DUAL_BAD_PTT_AFTER_SEND) { peer->ptt = 1; }

            if (channel->mode != 3 && channel->mode != 7) { peer->invalid_target = 1; }

            reply[4] = 0xfb;
            break;

        case 0x18:
            reply[4] = frame[4];
            reply[5] = 1;
            count = 2;
            break;

        case 0x1c:
            if (length == 7 && frame[5] == 0)
            {
                reply[4] = 0x1c;
                reply[5] = 0;
                reply[6] = peer->ptt && peer->fault == DUAL_BAD_PTT_AFTER_SEND
                           ? 2 : peer->ptt;
                count = 3;
            }
            else if (length == 7 && frame[5] == 0x03)
            {
                /* Use a distinct keyed reading to expose accidental RX reads. */
                const unsigned char keyed[] = { 0, 0x50, 0x52, 0x45, 1 };
                int tx = peer->letter[0] ^ peer->split;
                reply[4] = 0x1c;
                reply[5] = 3;
                memcpy(reply + 6, peer->ptt ? keyed : peer->satmode ? satellite[1].freq
                       : channels[0][tx].freq, 5);
                count = 7;
            }

            break;

        case 0x19:
        case 0x16:
        case 0x1a:
            if (length < 7) { break; }

            if (length > 7)
            {
                if (frame[4] == 0x16 && frame[5] == 0x5a)
                {
                    peer->satmode = frame[6];
                    peer->split = 0;
                }
                else if (frame[4] == 0x1a && frame[5] == 0x03)
                {
                    if (peer->fault != DUAL_IGNORE_DSP) { channel->width = frame[6]; }
                }
                else if (frame[4] == 0x1a && frame[5] == 0x06 && length == 9)
                {
                    channel->data = frame[6];

                    if (frame[7]) { channel->filter = frame[7]; }

                    record_registers(peer, channels);
                }
                else { break; }

                reply[4] = 0xfb;
                break;
            }

            if (frame[4] == 0x19 && frame[5] == 0x00) { reply[6] = frame[2]; }
            else if (frame[4] == 0x16 && frame[5] == 0x5a) { reply[6] = peer->fault == DUAL_BAD_SAT ? 2 : peer->satmode; }
            else if (frame[4] == 0x16 && frame[5] == 0x59) { reply[6] = 0; }
            else if (frame[4] == 0x1a && frame[5] == 0x03) { reply[6] = channel->width; }
            else if (frame[4] == 0x1a && frame[5] == 0x06) { reply[6] = channel->data; }
            else if (frame[4] == 0x1a && frame[5] == 0x07) { reply[6] = peer->satmode; }
            else { break; }

            reply[4] = frame[4];
            reply[5] = frame[5];
            count = 3;
            break;
        }

        /* Change the panel after capturing the reply for this command. */
        if (peer->panel_events_left && frame[4] == peer->panel_after_cmd
                && (!peer->panel_after_write || length > 7)
                && (frame[4] != 0x07 || (peer->panel_after_letter
                                         ? length == 7 && frame[5] <= 1
                                         : frame[5] == 0xd2))
                && (frame[4] != 0x26 || frame[5] == 1))
        {
            if (peer->panel_skip) { peer->panel_skip--; }
            else
            {
                if (peer->switch_receiver) { peer->band = !peer->band; }
                else if (peer->switch_letter)
                {
                    peer->letter[band] = !peer->letter[band];
                }
                else if (peer->exchange_bands)
                {
                    exchange_bands(peer, channels, &sub_split);
                }
                else { peer->satmode = !peer->satmode; }

                if (peer->fault_after_event) { peer->fault = peer->fault_after_event; }

                peer->panel_events_left--;
            }
        }

        reply[4 + count] = 0xfd;

        if (write_all(peer->fd, reply, 5 + count) != 0) { break; }
    }
}

void *run_dual_peer(void *arg)
{
    struct dual_peer *peer = arg;
    int listening = peer->fd < 0;

    if (listening)
    {
        struct timeval timeout = { 5, 0 };
        fd_set ready;

        FD_ZERO(&ready);
        FD_SET(peer->listener, &ready);

        if (select(peer->listener + 1, &ready, NULL, NULL, &timeout) != 1)
        {
            return NULL;
        }

        peer->fd = (int) accept(peer->listener, NULL, NULL);

        if (peer->fd < 0) { return NULL; }
    }

    serve(peer);

    if (listening) { close_test_socket(peer->fd); }

    return NULL;
}
