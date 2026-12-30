/*
 * Hamlib IC-7760 CI-V transaction tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

/*
 * Drives ic7760_caps over a socket pair and records the command byte of
 * every CI-V frame the backend emits, so that commands the IC-7760 does
 * not implement can be asserted against.
 *
 * Command numbers refer to the IC-7760 CI-V REFERENCE GUIDE, revision
 * A7788-8EX-2 (May 2025).
 */

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "icom.h"
#include "frame.h"
#include "misc.h"
#include "testicomsock.h"

#define MAX_RECORDED_FRAMES 64
#define MAX_FRAME_LEN 32

struct peer_case
{
    int fd;
    unsigned char frames[MAX_RECORDED_FRAMES][MAX_FRAME_LEN];
    size_t frame_len[MAX_RECORDED_FRAMES];
    /* the peer counts while the main thread takes marks, hence atomic */
    atomic_size_t frame_count;
    /* which band 07 D2 answers with, or -1 to reject it like the rest */
    atomic_int band_sel_answer;
    /* nonzero: accept 07 D0 and 07 D1, the Main and Sub selection */
    atomic_int ack_band_select;
    /* what the 15 xx meter reads answer, 0 to 255, or -1 to reject them */
    atomic_int meter_raw;
};

static const unsigned char nak[] = { 0xfe, 0xfe, 0xe0, 0xb2, 0xfa, 0xfd };
static const unsigned char ack[] = { 0xfe, 0xfe, 0xe0, 0xb2, 0xfb, 0xfd };

/*
 * Records the command byte of every frame and rejects it, so the backend
 * exercises its full command sequence without the test having to script
 * plausible answers for each one.
 */
static void *run_peer(void *arg)
{
    struct peer_case *test = arg;
    unsigned char frame[MAXFRAMELEN];
    size_t length;

    while (read_frame(test->fd, frame, sizeof(frame), &length) == 0)
    {
        if (length > 4 && length <= MAX_FRAME_LEN
                && test->frame_count < MAX_RECORDED_FRAMES)
        {
            memcpy(test->frames[test->frame_count], frame, length);
            test->frame_len[test->frame_count] = length;
            test->frame_count++;
        }

        /*
         * 07 D2 reads the selected band, so it has to come back with a
         * band rather than a rejection for the answer to be decoded.
         */
        if (length == 7 && frame[4] == 0x07 && frame[5] == 0xd2
                && test->band_sel_answer >= 0)
        {
            unsigned char band[] = { 0xfe, 0xfe, 0xe0, 0xb2, 0x07, 0xd2, 0x00, 0xfd };

            band[6] = (unsigned char) test->band_sel_answer;

            if (write_all(test->fd, band, sizeof(band)) != 0) { break; }

            continue;
        }

        if (length == 7 && frame[4] == 0x07
                && (frame[5] == 0xd0 || frame[5] == 0xd1) && test->ack_band_select)
        {
            if (write_all(test->fd, ack, sizeof(ack)) != 0) { break; }

            continue;
        }

        /* a meter answers 15 xx with its level in BCD, 00 00 ~ 02 55 */
        if (length == 7 && frame[4] == 0x15 && test->meter_raw >= 0)
        {
            int raw = test->meter_raw;
            unsigned char meter[] =
            { 0xfe, 0xfe, 0xe0, 0xb2, 0x15, 0x00, 0x00, 0x00, 0xfd };

            meter[5] = frame[5];
            meter[6] = (unsigned char) (raw / 100);
            meter[7] = (unsigned char) ((raw / 10 % 10) << 4 | raw % 10);

            if (write_all(test->fd, meter, sizeof(meter)) != 0) { break; }

            continue;
        }

        if (write_all(test->fd, nak, sizeof(nak)) != 0) { break; }
    }

    return NULL;
}

static int saw_command(const struct peer_case *test, unsigned char command)
{
    size_t i;

    for (i = 0; i < test->frame_count; i++)
    {
        if (test->frames[i][4] == command) { return 1; }
    }

    return 0;
}

/*
 * Frame layout is FE FE <rig> <ctrl> <payload...> FD, so a frame is
 * identified by the bytes between the header and the terminator.
 */
static int saw_payload(const struct peer_case *test,
                       const unsigned char *payload, size_t len)
{
    size_t i;

    for (i = 0; i < test->frame_count; i++)
    {
        if (test->frame_len[i] == len + 5
                && memcmp(&test->frames[i][4], payload, len) == 0)
        {
            return 1;
        }
    }

    return 0;
}

/*
 * Each of the calls below sends exactly one frame, so the frame recorded
 * at the mark taken before a call is that call's own and can be matched
 * whole rather than searched for.
 */
static int frame_is(const struct peer_case *test, size_t index,
                    const unsigned char *payload, size_t len)
{
    return index < test->frame_count
           && test->frame_len[index] == len + 5
           && memcmp(&test->frames[index][4], payload, len) == 0;
}

/*
 * Hamlib builds Icom frames of up to MAXFRAMELEN bytes, so the peer has
 * to be able to read one that long.  read_frame() gives up once its
 * buffer is full, which ends the peer thread and leaves every command
 * after it unanswered.
 */
static int send_oversized_frame(int fd)
{
    unsigned char frame[MAXFRAMELEN];
    size_t i;

    frame[0] = 0xfe;
    frame[1] = 0xfe;
    frame[2] = 0xb2;
    frame[3] = 0xe0;
    frame[4] = 0x17;                        /* send CW message */

    for (i = 5; i < sizeof(frame) - 1; i++) { frame[i] = 0x20; }

    frame[sizeof(frame) - 1] = 0xfd;

    return write_all(fd, frame, sizeof(frame));
}

/*
 * A meter's range is what the meter can read: 00 00 has to come out as
 * its minimum and 02 55 as its maximum, or a program that scales the
 * meter by its range draws readings off the scale.  These are the
 * meters the IC-7760 gives ranges of their own.
 */
static int meters_span_their_ranges(RIG *rig, struct peer_case *test)
{
    static const struct
    {
        const char *name;
        setting_t level;
    } meters[] =
    {
        { "S-meter", RIG_LEVEL_STRENGTH },
        { "Po meter", RIG_LEVEL_RFPOWER_METER_WATTS },
        { "SWR meter", RIG_LEVEL_SWR },
        { "COMP meter", RIG_LEVEL_COMP_METER },
        { "Vd meter", RIG_LEVEL_VD_METER },
        { "Id meter", RIG_LEVEL_ID_METER },
    };
    size_t i;
    int end;
    int failed = 0;

    for (i = 0; i < sizeof(meters) / sizeof(meters[0]); i++)
    {
        const gran_t *gran =
            &STATE(rig)->level_gran[rig_setting2idx(meters[i].level)];
        int is_float = RIG_LEVEL_IS_FLOAT(meters[i].level) != 0;

        for (end = 0; end < 2; end++)
        {
            value_t val;
            float got, want;
            int retval;

            test->meter_raw = end ? 255 : 0;
            retval = rig_get_level(rig, RIG_VFO_CURR, meters[i].level, &val);

            if (retval != RIG_OK)
            {
                fprintf(stderr, "%s at %s: %s\n", meters[i].name,
                        end ? "02 55" : "00 00", rigerror(retval));
                failed = 1;
                continue;
            }

            got = is_float ? val.f : (float) val.i;

            if (end)
            {
                want = is_float ? gran->max.f : (float) gran->max.i;
            }
            else
            {
                want = is_float ? gran->min.f : (float) gran->min.i;
            }

            /* written so that a NaN reading fails */
            if (!(fabsf(got - want) <= 0.001f))
            {
                fprintf(stderr, "%s reads %g at %s, but its range %s at %g\n",
                        meters[i].name, got, end ? "02 55" : "00 00",
                        end ? "ends" : "starts", want);
                failed = 1;
            }
        }
    }

    test->meter_raw = -1;
    return failed;
}

int main(void)
{
    int sockets[2];
    pthread_t thread;
    struct peer_case test =
    {
        .fd = -1, .frame_count = 0, .band_sel_answer = -1, .ack_band_select = 0,
        .meter_raw = -1
    };
    unsigned char oversized_reply[MAXFRAMELEN];
    size_t oversized_reply_len = 0;
    int oversized_answered;
    struct icom_priv_data *priv;
    static const unsigned char backlight_full[] = { 0x14, 0x19, 0x02, 0x55 };
    static const unsigned char dual_watch_on[] = { 0x07, 0xc1 };
    static const unsigned char transceive_on[] = { 0x1a, 0x05, 0x01, 0x50, 0x01 };
    static const unsigned char ant1_rx_on[] = { 0x12, 0x00, 0x01 };
    static const unsigned char voice_mem_3[] = { 0x28, 0x00, 0x03 };
    static const unsigned char voice_mem_stop[] = { 0x28, 0x00, 0x00 };
    static const unsigned char read_main_freq[] = { 0x25, 0x00 };
    static const unsigned char read_sub_freq[] = { 0x25, 0x01 };
    static const unsigned char read_main_mode[] = { 0x26, 0x00 };
    static const unsigned char read_sub_mode[] = { 0x26, 0x01 };
    static const unsigned char read_band_sel[] = { 0x07, 0xd2 };
    static const unsigned char read_ovf[] = { 0x15, 0x07 };
    static const unsigned char ip_plus_on[] = { 0x16, 0x65, 0x01 };
    /* 27 15 <scope> <span/2 in BCD>: 50 kHz goes on the wire as 25 kHz */
    static const unsigned char span_main_set[] =
    { 0x27, 0x15, 0x00, 0x00, 0x50, 0x02, 0x00, 0x00 };
    static const unsigned char span_sub_set[] =
    { 0x27, 0x15, 0x01, 0x00, 0x50, 0x02, 0x00, 0x00 };
    static const unsigned char span_main_read[] = { 0x27, 0x15, 0x00 };
    static const unsigned char span_sub_read[] = { 0x27, 0x15, 0x01 };
    powerstat_t status = RIG_POWER_OFF;
    size_t main_freq_mark, sub_freq_mark, main_mode_mark, sub_mode_mark;
    size_t band_sel_mark, ovf_mark, ip_plus_mark;
    size_t span_main_set_mark, span_sub_set_mark;
    size_t span_main_read_mark, span_sub_read_mark;
    size_t span_tx_mark;
    static const unsigned char select_main[] = { 0x07, 0xd0 };
    static const unsigned char select_sub[] = { 0x07, 0xd1 };
    value_t span;
    vfo_t selected_main = RIG_VFO_NONE, selected_sub = RIG_VFO_NONE;
    vfo_t selected_after_refusal = RIG_VFO_NONE;
    int main_sel_retval, sub_sel_retval;
    int get_vfo_survived;
    int meters_failed;
    int ovf_retval, ip_plus_retval;
    int ovf_status = 0;
    rmode_t mode;
    pbwidth_t width;
    freq_t freq;
    int voice_retval;
    value_t backlight;
    value_t ant_option;
    RIG *rig;
    int parm_retval;
    int failed = 0;
    /* rig_caps is documented read-only; hold a copy to prove it stayed so */
    static struct rig_caps caps_snapshot;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

#endif

    memcpy(&caps_snapshot, &ic7760_caps, sizeof(caps_snapshot));

    rig_register(&ic7760_caps);
    rig = rig_init(RIG_MODEL_IC7760);

    if (rig == NULL)
    {
        fprintf(stderr, "rig_init failed\n");
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    if (open_test_connection(sockets) != 0)
    {
        fprintf(stderr, "test socket setup failed\n");
        rig_cleanup(rig);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;
    priv = (struct icom_priv_data *) STATE(rig)->priv;
    priv->serial_USB_echo_off = 1;
    STATE(rig)->comm_state = 1;
    rig_set_current_vfo_state(rig, RIG_VFO_MAIN);

    /*
     * Before anything else, so that a peer which survived leaves the
     * socket empty for the exchanges that follow.
     */
    send_oversized_frame(sockets[0]);
    set_read_timeout(sockets[0], 1000);
    oversized_answered = read_frame(sockets[0], oversized_reply,
                                    sizeof(oversized_reply),
                                    &oversized_reply_len) == 0;
    set_read_timeout(sockets[0], 0);

    rig_get_powerstat(rig, &status);

    backlight.f = 1.0f;
    parm_retval = rig_set_parm(rig, RIG_PARM_BACKLIGHT, backlight);
    rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_DUAL_WATCH, 1);
    rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_TRANSCEIVE, 1);
    ant_option.i = 1;
    rig_set_ant(rig, RIG_VFO_CURR, RIG_ANT_1, ant_option);
    voice_retval = rig_send_voice_mem(rig, RIG_VFO_CURR, 3);
    rig_stop_voice_mem(rig, RIG_VFO_CURR);

    /*
     * Commands 25 and 26 name the band outright, so the byte they carry
     * does not depend on which band is selected.  Ask for both bands
     * with Sub selected, where reading that byte as selected and
     * unselected instead comes out reversed.
     */
    rig_set_current_vfo_state(rig, RIG_VFO_SUB);
    main_freq_mark = test.frame_count;
    rig_get_freq(rig, RIG_VFO_MAIN, &freq);
    sub_freq_mark = test.frame_count;
    rig_get_freq(rig, RIG_VFO_SUB, &freq);
    main_mode_mark = test.frame_count;
    rig_get_mode(rig, RIG_VFO_MAIN, &mode, &width);
    sub_mode_mark = test.frame_count;
    rig_get_mode(rig, RIG_VFO_SUB, &mode, &width);

    /*
     * 07 D2 reads which band the front panel has selected, answering 00
     * for Main and 01 for Sub.  rig_get_vfo() caches its answer, so both
     * bands are only seen with the cache switched off.
     */
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    band_sel_mark = test.frame_count;
    test.band_sel_answer = 0x00;
    main_sel_retval = rig_get_vfo(rig, &selected_main);
    test.band_sel_answer = 0x01;
    sub_sel_retval = rig_get_vfo(rig, &selected_sub);

    /*
     * The OVF indicator is read with 15 07, and IP Plus is switched with
     * 16 65.  Both are implemented by the shared Icom code, so all the
     * rig has to do is advertise them.
     */
    ovf_mark = test.frame_count;
    ovf_retval = rig_get_func(rig, RIG_VFO_CURR, RIG_FUNC_OVF_STATUS, &ovf_status);
    ip_plus_mark = test.frame_count;
    ip_plus_retval = rig_set_ext_func(rig, RIG_VFO_CURR,
                                      rig_ext_token_lookup(rig, "IPP"), 1);

    /*
     * The scope commands name their scope outright, 00 for Main and 01
     * for Sub, so RIG_VFO_CURR has to follow the selected band rather
     * than always landing on Main.
     */
    span.i = 50000;
    rig_set_current_vfo_state(rig, RIG_VFO_MAIN);
    span_main_set_mark = test.frame_count;
    rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, span);
    span_main_read_mark = test.frame_count;
    rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, &span);
    rig_set_current_vfo_state(rig, RIG_VFO_SUB);
    span_sub_set_mark = test.frame_count;
    span.i = 50000;
    rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, span);
    span_sub_read_mark = test.frame_count;
    rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, &span);

    /*
     * For RIG_VFO_TX rig_set_level() selects the receiver icom_set_vfo()
     * picks for TX, Sub on this rig, and passes RIG_VFO_TX on: the scope
     * byte has to name that same receiver.
     */
    test.ack_band_select = 1;
    rig_set_current_vfo_state(rig, RIG_VFO_MAIN);
    span.i = 50000;
    span_tx_mark = test.frame_count;
    rig_set_level(rig, RIG_VFO_TX, RIG_LEVEL_SPECTRUM_SPAN, span);
    test.ack_band_select = 0;

    meters_failed = meters_span_their_ranges(rig, &test);

    /*
     * A rig that refuses 07 D2 must cost this handle its get_vfo and no
     * one else's.  rig_caps is one static per model, shared by every rig
     * opened from it, so anything written there outlives this handle.
     */
    test.band_sel_answer = -1;
    rig_get_vfo(rig, &selected_after_refusal);
    get_vfo_survived = ic7760_caps.get_vfo != NULL;

    stop_test_peer(sockets, thread);

    if (meters_failed) { failed = 1; }

    if (!get_vfo_survived)
    {
        fprintf(stderr, "one refused 07 D2 cleared get_vfo in ic7760_caps,"
                " which every IC-7760 in the process shares\n");
        failed = 1;
    }

    if (!oversized_answered)
    {
        fprintf(stderr, "a frame of %d bytes stopped the peer, so nothing after"
                " it was answered\n", MAXFRAMELEN);
        failed = 1;
    }

    /*
     * The command table defines 18 00 and 18 01 to switch the transceiver
     * off and on; there is no form of 18 that reads the power state.
     */
    if (saw_command(&test, 0x18))
    {
        fprintf(stderr, "get_powerstat sent command 18, which the rig has no"
                " read form of\n");
        failed = 1;
    }

    if (test.frame_count == 0)
    {
        fprintf(stderr, "get_powerstat sent nothing at all\n");
        failed = 1;
    }

    /*
     * The backlight brightness is command 14 19, data 00 00 ~ 02 55.
     * rig_set_parm() must reach the rig rather than being rejected by the
     * backend for lack of a mapping.
     */
    if (parm_retval == -RIG_EINVAL)
    {
        fprintf(stderr, "set_parm BACKLIGHT was rejected by the backend\n");
        failed = 1;
    }

    if (!saw_payload(&test, backlight_full, sizeof(backlight_full)))
    {
        fprintf(stderr, "set_parm BACKLIGHT did not send 14 19 02 55\n");
        failed = 1;
    }

    /* Dual watch is 07 C1 to switch on, 07 C0 off and 07 C2 to read. */
    if (!saw_payload(&test, dual_watch_on, sizeof(dual_watch_on)))
    {
        fprintf(stderr, "set_func DUAL_WATCH did not send 07 C1\n");
        failed = 1;
    }

    /* CI-V transceive is 1A 05 01 50, data 00 or 01. */
    if (!saw_payload(&test, transceive_on, sizeof(transceive_on)))
    {
        fprintf(stderr, "set_func TRANSCEIVE did not send 1A 05 01 50 01\n");
        failed = 1;
    }

    /*
     * Selecting an antenna is 12 with the antenna as its subcommand and
     * the RX antenna as its data byte, so ANT1 with the RX antenna on is
     * 12 00 01.  The rig acknowledges the three-byte form.
     */
    if (!saw_payload(&test, ant1_rx_on, sizeof(ant1_rx_on)))
    {
        fprintf(stderr, "set_ant ANT1 did not send 12 00 01\n");
        failed = 1;
    }

    /*
     * The voice memories are advertised as eight channels, so a client
     * has to be able to transmit them: 28 00 with the memory as its data
     * byte, 01 through 08, and 28 00 00 to stop.
     */
    if (voice_retval == -RIG_ENAVAIL)
    {
        fprintf(stderr, "send_voice_mem is not wired up, so the advertised"
                " voice memories cannot be transmitted\n");
        failed = 1;
    }

    if (!saw_payload(&test, voice_mem_3, sizeof(voice_mem_3)))
    {
        fprintf(stderr, "send_voice_mem 3 did not send 28 00 03\n");
        failed = 1;
    }

    if (!saw_payload(&test, voice_mem_stop, sizeof(voice_mem_stop)))
    {
        fprintf(stderr, "stop_voice_mem did not send 28 00 00\n");
        failed = 1;
    }

    /* 25 and 26 take 00 for Main and 01 for Sub. */
    if (!frame_is(&test, main_freq_mark, read_main_freq, sizeof(read_main_freq)))
    {
        fprintf(stderr, "get_freq MAIN did not send 25 00 with Sub selected\n");
        failed = 1;
    }

    if (!frame_is(&test, sub_freq_mark, read_sub_freq, sizeof(read_sub_freq)))
    {
        fprintf(stderr, "get_freq SUB did not send 25 01 with Sub selected\n");
        failed = 1;
    }

    if (!frame_is(&test, main_mode_mark, read_main_mode, sizeof(read_main_mode)))
    {
        fprintf(stderr, "get_mode MAIN did not send 26 00 with Sub selected\n");
        failed = 1;
    }

    if (!frame_is(&test, sub_mode_mark, read_sub_mode, sizeof(read_sub_mode)))
    {
        fprintf(stderr, "get_mode SUB did not send 26 01 with Sub selected\n");
        failed = 1;
    }

    /* 27 15 carries the scope as its first data byte: 00 Main, 01 Sub. */
    if (!frame_is(&test, span_main_set_mark, span_main_set, sizeof(span_main_set)))
    {
        fprintf(stderr, "set_level SPECTRUM_SPAN CURR did not send 27 15 00"
                " with Main selected\n");
        failed = 1;
    }

    if (!frame_is(&test, span_main_read_mark, span_main_read, sizeof(span_main_read)))
    {
        fprintf(stderr, "get_level SPECTRUM_SPAN CURR did not send 27 15 00"
                " with Main selected\n");
        failed = 1;
    }

    if (!frame_is(&test, span_sub_set_mark, span_sub_set, sizeof(span_sub_set)))
    {
        fprintf(stderr, "set_level SPECTRUM_SPAN CURR did not send 27 15 01"
                " with Sub selected\n");
        failed = 1;
    }

    if (!frame_is(&test, span_sub_read_mark, span_sub_read, sizeof(span_sub_read)))
    {
        fprintf(stderr, "get_level SPECTRUM_SPAN CURR did not send 27 15 01"
                " with Sub selected\n");
        failed = 1;
    }

    if (!frame_is(&test, span_tx_mark, select_sub, sizeof(select_sub))
            || !frame_is(&test, span_tx_mark + 1, span_sub_set, sizeof(span_sub_set))
            || !frame_is(&test, span_tx_mark + 2, select_main, sizeof(select_main)))
    {
        fprintf(stderr, "set_level SPECTRUM_SPAN TX with Main selected did not"
                " send 07 D1, 27 15 01, 07 D0\n");
        failed = 1;
    }

    /*
     * Without get_vfo wired up the backend cannot follow the front
     * panel, and dumpcaps reports the rig cannot read its VFO at all.
     */
    if (main_sel_retval == -RIG_ENAVAIL || sub_sel_retval == -RIG_ENAVAIL)
    {
        fprintf(stderr, "get_vfo is not wired up, so the Main/Sub selection"
                " cannot be read\n");
        failed = 1;
    }

    if (!frame_is(&test, band_sel_mark, read_band_sel, sizeof(read_band_sel)))
    {
        fprintf(stderr, "get_vfo did not send 07 D2\n");
        failed = 1;
    }

    if (selected_main != RIG_VFO_MAIN)
    {
        fprintf(stderr, "get_vfo read 07 D2 00 as %s, not Main\n",
                rig_strvfo(selected_main));
        failed = 1;
    }

    if (selected_sub != RIG_VFO_SUB)
    {
        fprintf(stderr, "get_vfo read 07 D2 01 as %s, not Sub\n",
                rig_strvfo(selected_sub));
        failed = 1;
    }

    if (ovf_retval == -RIG_ENAVAIL)
    {
        fprintf(stderr, "get_func OVF_STATUS was rejected by the backend\n");
        failed = 1;
    }

    if (!frame_is(&test, ovf_mark, read_ovf, sizeof(read_ovf)))
    {
        fprintf(stderr, "get_func OVF_STATUS did not send 15 07\n");
        failed = 1;
    }

    if (ip_plus_retval == -RIG_EINVAL)
    {
        fprintf(stderr, "set_ext_func IPP was rejected by the backend\n");
        failed = 1;
    }

    if (!frame_is(&test, ip_plus_mark, ip_plus_on, sizeof(ip_plus_on)))
    {
        fprintf(stderr, "set_ext_func IPP did not send 16 65 01\n");
        failed = 1;
    }

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);

    /*
     * Wider than the get_vfo case above: no field of the shared caps may
     * change, whatever this test made the library do.
     */
    if (memcmp(&caps_snapshot, &ic7760_caps, sizeof(caps_snapshot)) != 0)
    {
        fprintf(stderr, "ic7760_caps changed while the test ran, but the"
                " model's caps are shared by every handle in the process\n");
        failed = 1;
    }

#ifdef _WIN32
    WSACleanup();
#endif

    return failed;
}
