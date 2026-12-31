/*
 * Frame tests for IC-9700 receiver, VFO and spectrum scope addressing.
 *
 * The IC-9700 has a Main and a Sub receiver, each with its own VFO A
 * and B, so the selected VFO can be MAIN_A, MAIN_B, SUB_A or SUB_B.
 * The scope commands take 00 for the Main scope and 01 for the Sub
 * scope: the byte follows the receiver, never the VFO letter.  A fake
 * rig on a socket pair records every frame the backend sends.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "misc.h"
#include "icom.h"
#include "icom_defs.h"
#include "frame.h"
#include "testicomdual.h"
#include "testicomsock.h"

#define MAX_RECORDED_FRAMES 64
#define MAX_FRAME_LEN 32

struct peer_case
{
    int fd;
    unsigned char rig_addr;
    unsigned char frames[MAX_RECORDED_FRAMES][MAX_FRAME_LEN];
    size_t frame_len[MAX_RECORDED_FRAMES];
    /* the peer counts while the main thread takes marks, hence atomic */
    atomic_size_t frame_count;
    /* the band 07 D2 reports: 00 Main, 01 Sub */
    unsigned char band;
    /* set by the main thread between commands, hence atomic */
    atomic_int band_reply;
};

enum { BAND_ANSWER, BAND_REFUSE, BAND_SILENT };

/*
 * Records every frame; the frame itself is the evidence.  VFO selection
 * (command 07) is acknowledged so that rig_set_vfo() records the VFO it
 * selected, SATMODE is off and other requests are rejected. Only 07 D0 and
 * 07 D1 change the band that 07 D2 reports; 07 00 and 07 01 pick a VFO
 * of the band already selected.  07 D2 itself is answered, refused or
 * left unanswered, as band_reply says.
 */
static void *run_peer(void *arg)
{
    struct peer_case *test = arg;
    unsigned char frame[MAXFRAMELEN];
    unsigned char nak[6] = { 0xfe, 0xfe, CTRLID, 0x00, 0xfa, 0xfd };
    unsigned char ack[6] = { 0xfe, 0xfe, CTRLID, 0x00, 0xfb, 0xfd };
    unsigned char sat[8] = { 0xfe, 0xfe, CTRLID, 0x00, C_CTL_FUNC, S_FUNC_SATM,
                             0x00, 0xfd
                           };
    unsigned char band[8] = { 0xfe, 0xfe, CTRLID, 0x00, C_SET_VFO, S_BAND_SEL,
                              0x00, 0xfd
                            };
    size_t length;

    nak[3] = test->rig_addr;
    ack[3] = test->rig_addr;
    sat[3] = test->rig_addr;
    band[3] = test->rig_addr;

    while (read_frame(test->fd, frame, sizeof(frame), &length) == 0)
    {
        const unsigned char *reply = frame[4] == C_SET_VFO ? ack : nak;
        size_t reply_len = sizeof(nak);

        if (length <= MAX_FRAME_LEN && test->frame_count < MAX_RECORDED_FRAMES)
        {
            memcpy(test->frames[test->frame_count], frame, length);
            test->frame_len[test->frame_count] = length;
            test->frame_count++;
        }

        if (length == 7 && frame[4] == C_CTL_FUNC && frame[5] == S_FUNC_SATM)
        {
            reply = sat;
            reply_len = sizeof(sat);
        }
        else if (length == 7 && frame[4] == C_SET_VFO)
        {
            if (frame[5] == S_MAIN) { test->band = 0x00; }
            else if (frame[5] == S_SUB) { test->band = 0x01; }
            else if (frame[5] == S_BAND_SEL && test->band_reply == BAND_SILENT)
            {
                continue;
            }
            else if (frame[5] == S_BAND_SEL && test->band_reply == BAND_REFUSE)
            {
                reply = nak;
            }
            else if (frame[5] == S_BAND_SEL)
            {
                band[6] = test->band;
                reply = band;
                reply_len = sizeof(band);
            }
        }

        if (write_all(test->fd, reply, reply_len) != 0) { break; }
    }

    return NULL;
}

/* Frame layout is FE FE <rig> <ctrl> <payload...> FD. */
static int frame_is(const struct peer_case *test, size_t index,
                    const unsigned char *payload, size_t len)
{
    return index < test->frame_count
           && test->frame_len[index] == len + 5
           && memcmp(&test->frames[index][4], payload, len) == 0;
}

static int expect_frequency(RIG *rig, vfo_t vfo, freq_t expected)
{
    freq_t freq = 0;
    int status = rig_get_freq(rig, vfo, &freq);

    if (status == RIG_OK && freq == expected) { return 0; }

    fprintf(stderr, "%s frequency %.0f (status %d), expected %.0f\n",
            rig_strvfo(vfo), freq, status, expected);
    return 1;
}

static int check_routing(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    int satmode;

    if (expect_frequency(rig, RIG_VFO_SUB, 435100000) || peer->band
            || peer->letter_selections
            || expect_frequency(rig, RIG_VFO_B, 145200000) || peer->band
            || rig_set_vfo(rig, RIG_VFO_SUB) != RIG_OK
            || expect_frequency(rig, RIG_VFO_B, 435200000) || !peer->band)
    {
        fprintf(stderr, "Sub and B lost their receiver identity\n");
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->letter[0] = 1;
    peer->scanning = 1;
    int selections = peer->band_selections;

    if (expect_frequency(rig, RIG_VFO_MAIN, 145200000)
            || rig_get_mode(rig, RIG_VFO_MAIN, &mode, &width) != RIG_OK
            || mode != RIG_MODE_LSB || width != RIG_PASSBAND_NORMAL
            || peer->band_selections != selections || !peer->scanning)
    {
        fprintf(stderr,
                "Main observation while on Sub selected a VFO or invented width\n");
        return 1;
    }

    peer->scanning = 0;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK) { return 1; }

    /* An unreported panel change reverses what 25 00 and 25 01 mean. */
    peer->letter[0] = 1;

    if (expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || rig_get_mode(rig, RIG_VFO_MAIN_B, &mode, &width) != RIG_OK
            || mode != RIG_MODE_LSB || width <= 0) { return 1; }

    peer->letter[0] = 1;
    peer->scanning = 1;
    selections = peer->band_selections;
    int letters = peer->letter_selections;

    if (rig_get_vfo_info(rig, RIG_VFO_MAIN_B, &freq, &mode, &width,
                         &split, &satmode) != RIG_OK
            || freq != 145200000 || mode != RIG_MODE_LSB || width <= 0
            || rig_get_vfo_info(rig, RIG_VFO_SUB_A, &freq, &mode, &width,
                                &split, &satmode) != RIG_OK
            || freq != 0 || mode != RIG_MODE_NONE || width != 0
            || peer->letter_selections != letters || !peer->scanning
            || peer->band_selections != selections)
    {
        fprintf(stderr, "Passive poll switched VFOs or mixed named caches\n");
        return 1;
    }

    peer->scanning = 0;

    if (rig_set_freq(rig, RIG_VFO_MAIN_B, 145300000) != RIG_OK
            || peer->freq[0][0] != 145100000 || peer->freq[0][1] != 145300000
            || rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_RTTY,
                            RIG_PASSBAND_NOCHANGE) != RIG_OK
            || peer->mode[0][0] != S_USB || peer->mode[0][1] != S_RTTY
            || peer->letter[0] || peer->band)
    {
        fprintf(stderr, "Named write changed the wrong register or selection\n");
        return 1;
    }

    peer->band = 1;

    if (expect_frequency(rig, RIG_VFO_B, 435200000) || !peer->band)
    {
        fprintf(stderr, "Bare B ignored a panel receiver change\n");
        return 1;
    }

    peer->fault = DUAL_BAD_BAND;
    selections = peer->band_selections;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) == RIG_OK
            || peer->band_selections != selections)
    {
        fprintf(stderr, "Invalid 07 D2 response was trusted\n");
        return 1;
    }

    return 0;
}

static int check_mode_target(RIG *rig, struct dual_peer *peer)
{
    rmode_t mode;
    pbwidth_t width;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_send_morse(rig, RIG_VFO_SUB_A, "E") != RIG_OK || peer->band
            || rig_set_vfo(rig, RIG_VFO_SUB_A) != RIG_OK
            || rig_send_morse(rig, RIG_VFO_MAIN_B, "E") != -RIG_EINVAL
            || peer->morse != 1 || !peer->band)
    {
        fprintf(stderr, "Morse mode check and send used different targets\n");
        return 1;
    }

    if (rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_PKTUSB, 2350) != RIG_OK
            || rig_get_mode(rig, RIG_VFO_MAIN_B, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTUSB || width != 2400 || !peer->band
            || rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
            || mode != RIG_MODE_CW || width != 500)
    {
        fprintf(stderr, "DATA mode or DSP filter applied to the wrong VFO\n");
        return 1;
    }

    return 0;
}

static int check_named_writes(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || expect_frequency(rig, RIG_VFO_MAIN_A, 145100000)) { return 1; }

    peer->fault = DUAL_TOGGLE_AT_WRITE;

    if (rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_AM, 15000) != -RIG_ENAVAIL
            || rig_set_mode(rig, RIG_VFO_SUB_A, RIG_MODE_PKTAM, 120) != -RIG_ENAVAIL
            || peer->mode_writes) { return 1; }

    if (rig_set_freq(rig, RIG_VFO_MAIN_B, 145200000)
            || rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_LSB, 2100)
            || peer->freq_writes || peer->mode_writes || peer->injected)
    {
        fprintf(stderr, "Redundant transfer exposed the other letter\n");
        return 1;
    }

    int ret = rig_set_freq(rig, RIG_VFO_MAIN_B, 145203000);
    peer->fault = DUAL_NORMAL;

    /* The switch happened as the radio executed 25 00. Do not replay
     * the mutation or hide the effect behind either cached value. */
    if (ret != -RIG_EPROTO || peer->injected != 1 || peer->freq_writes != 1
            || peer->letter[0]
            || peer->freq[0][0] != 145203000 || peer->freq[0][1] != 145200000
            || expect_frequency(rig, RIG_VFO_MAIN_A, 145203000)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)) { return 1; }

    peer->fault = DUAL_TOGGLE_AT_WRITE;
    ret = rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_FM, RIG_PASSBAND_NOCHANGE);

    if (ret != -RIG_EPROTO || peer->injected != 2 || peer->mode_writes != 1
            || peer->letter[0] || peer->mode[0][1] != S_LSB) { return 1; }

    peer->fault = DUAL_IGNORE_DSP;
    ret = rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_USB, 2350);

    if (ret != -RIG_EPROTO || peer->mode_writes != 2 || peer->letter[0]
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145225000)
            || peer->freq[0][0] != 145203000 || peer->freq[0][1] != 145225000)
    {
        fprintf(stderr, "Rejected named write lost the RX letter\n");
        return 1;
    }

    peer->fault = DUAL_SWITCH_AT_MODE;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_B)) { return 1; }

    ret = rig_set_mode(rig, RIG_VFO_SUB, RIG_MODE_PKTFM, RIG_PASSBAND_NOCHANGE);
    return ret != -RIG_EPROTO || peer->injected != 3 || peer->mode_writes != 3
           || peer->mode[0][1] != S_FM || peer->data[0][1]
           || peer->mode[1][0] != S_CW;
}

static int check_named_letter_change(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_after_letter = 1;
    peer->switch_letter = 1;

    if (rig_set_vfo(rig, RIG_VFO_SUB_A)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_events_left = 1;

    if (rig_get_freq(rig, RIG_VFO_MAIN_B, &freq) != -RIG_EPROTO
            || peer->panel_events_left
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000))
    {
        fprintf(stderr, "A/B switch contaminated the Main B frequency\n");
        return 1;
    }

    peer->panel_events_left = 1;

    if (rig_get_mode(rig, RIG_VFO_SUB_B, &mode, &width) != -RIG_EPROTO
            || peer->panel_events_left || peer->letter[1] || peer->band
            || rig_get_mode(rig, RIG_VFO_SUB_B, &mode, &width)
            || mode != RIG_MODE_CWR || width != 400)
    {
        fprintf(stderr, "A/B switch contaminated the Sub B mode\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_SUB_A)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    rig_invalidate_cache_vfo(rig);
    peer->switch_letter = 0;
    peer->exchange_bands = 1;
    peer->panel_events_left = 1;
    return rig_get_freq(rig, RIG_VFO_MAIN_B, &freq) != -RIG_EPROTO
           || peer->panel_events_left
           || expect_frequency(rig, RIG_VFO_MAIN_B, 435200000);
}

static int check_named_receiver_change(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    int failed = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_vfo(rig, RIG_VFO_SUB_A)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->switch_receiver = 1;
    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_events_left = 1;
    int ret = rig_get_freq(rig, RIG_VFO_MAIN_B, &freq);

    if (ret != -RIG_EPROTO || peer->panel_events_left || !peer->band
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000))
    {
        fprintf(stderr, "Receiver switch contaminated the Main B frequency\n");
        failed = 1;
    }

    /* A letter restore here would select A on Sub, where B is active. */
    if (rig_set_vfo(rig, RIG_VFO_SUB_B)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_after_cmd = C_RD_MODE;
    peer->panel_events_left = 1;
    ret = rig_get_mode(rig, RIG_VFO_MAIN_B, &mode, &width);

    if (ret != -RIG_EPROTO || peer->panel_events_left || !peer->band
            || !peer->letter[1] || rig_get_mode(rig, RIG_VFO_MAIN_B, &mode, &width)
            || mode != RIG_MODE_LSB || width != 2100)
    {
        fprintf(stderr, "Receiver switch leaked mode or restored the wrong letter\n");
        failed = 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_events_left = 1;
    ret = rig_set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_FM, RIG_PASSBAND_NOCHANGE);

    if (ret != -RIG_EPROTO || peer->panel_events_left || peer->mode_writes
            || peer->mode[1][1] != S_CWR || peer->mode[0][1] != S_LSB)
    {
        fprintf(stderr, "Mode write followed the panel to Sub\n");
        failed = 1;
    }

    /* Switch just after the last receiver check before the write. */
    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_skip = 1;
    peer->panel_events_left = 1;
    ret = rig_set_mode(rig, RIG_VFO_MAIN, RIG_MODE_FM, RIG_PASSBAND_NOCHANGE);

    if (ret != -RIG_EPROTO || peer->panel_events_left || peer->mode_writes != 1
            || peer->mode[0][0] != S_FM || peer->mode[0][1] != S_LSB
            || peer->mode[1][0] != S_CW || peer->mode[1][1] != S_CWR)
    {
        fprintf(stderr, "Late receiver change redirected a Main write\n");
        failed = 1;
    }

    return failed;
}

static int check_relative(RIG *rig, struct dual_peer *peer)
{
    const int timeouts[] = { 0, 1000, HAMLIB_CACHE_ALWAYS };
    struct rig_cache_routing_snapshot routing;
    rmode_t mode;
    pbwidth_t width;

    for (int t = 0; t < 3; t++)
    {
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, timeouts[t]);

        if (t && rig_set_vfo(rig, RIG_VFO_MAIN) != RIG_OK) { return 1; }

        peer->split = 0;
        peer->letter[0] = t & 1;
        int rx = peer->letter[0];
        int before = t ? peer->freq[0][rx] : 145100000;
        int selections = peer->letter_selections + peer->band_selections;

        if (rig_set_split_freq(rig, RIG_VFO_CURR, 145310000 + t) != RIG_OK
                || !peer->split || peer->freq[0][!rx] != 145310000 + t
                || rig_set_mode(rig, RIG_VFO_OTHER, RIG_MODE_PKTFM, 10000) != RIG_OK
                || peer->mode[0][!rx] != S_FM || !peer->data[0][!rx]
                || peer->filter[0][!rx] != 2
                || rig_get_mode(rig, RIG_VFO_OTHER, &mode, &width) != RIG_OK
                || mode != RIG_MODE_PKTFM || width != 10000
                || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_USB,
                                      RIG_PASSBAND_NOCHANGE) != RIG_OK
                || peer->data[0][!rx] || peer->filter[0][!rx] != 2
                || peer->mode[0][!rx] != S_USB
                || rig_set_freq(rig, RIG_VFO_OTHER, 145320000 + t) != RIG_OK
                || peer->freq[0][!rx] != 145320000 + t || peer->freq[0][rx] != before
                || peer->letter[0] != rx || peer->band
                || selections != peer->letter_selections + peer->band_selections)
        {
            fprintf(stderr, "Relative Main target failed at cache %d\n", timeouts[t]);
            return 1;
        }

        if (rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON,
                              RIG_VFO_MAIN_B) != RIG_OK) { return 1; }

        if (t == 2)
        {
            peer->fault = DUAL_BAD_BAND;
            int ret = rig_set_vfo(rig, RIG_VFO_B);
            peer->fault = DUAL_NORMAL;
            rig_get_cache_routing_snapshot(rig, &routing);

            if (ret != -RIG_EPROTO || routing.tx_vfo != RIG_VFO_CURR
                    || routing.rx_vfo != RIG_VFO_CURR) { return 1; }
        }
        else { peer->letter[0] = 1; }

        before = peer->freq[0][1];
        int old_mode = peer->mode[0][1];
        selections = peer->letter_selections + peer->band_selections;

        if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145330000 + t,
                                    RIG_MODE_CW, 3) != RIG_OK
                || peer->freq[0][1] != before || peer->mode[0][1] != old_mode
                || peer->freq[0][0] != 145330000 + t || peer->mode[0][0] != S_CW
                || peer->filter[0][0] != 3 || !peer->letter[0]
                || selections != peer->letter_selections + peer->band_selections)
        {
            fprintf(stderr, "Split trusted an obsolete letter\n");
            return 1;
        }
    }

    return 0;
}

static int check_relative_recovery(RIG *rig, struct dual_peer *peer)
{
    const vfo_t main_vfo[] = { RIG_VFO_MAIN_A, RIG_VFO_MAIN_B };

    for (int rx = 0; rx <= 1; rx++)
    {
        vfo_t tx = main_vfo[!rx];
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL,
                                 rx ? HAMLIB_CACHE_ALWAYS : 0);

        if (rig_set_split_vfo(rig, main_vfo[rx], RIG_SPLIT_ON, tx)) { return 1; }

        int before = peer->freq[0][rx];

        if (rig_set_split_freq(rig, RIG_VFO_CURR, 145525000)
                || expect_frequency(rig, tx, 145525000)
                || rig_set_split_freq(rig, RIG_VFO_CURR, 145550000)
                || peer->freq[0][!rx] != 145550000 || peer->freq[0][rx] != before
                || peer->letter[0] != rx)
        {
            fprintf(stderr, "Named read redirected the next split write\n");
            return 1;
        }

        peer->fault = DUAL_REFUSE_FREQ;
        int ret = rig_set_split_freq(rig, RIG_VFO_CURR, 145575000);
        peer->fault = DUAL_NORMAL;

        if (ret != -RIG_ERJCTED || expect_frequency(rig, tx, 145550000)
                || peer->letter[0] != rx
                || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_CW, 0)
                || peer->mode[0][!rx] != S_CW
                || expect_frequency(rig, tx, 145550000)
                || rig_set_freq(rig, RIG_VFO_OTHER, 145600000)
                || expect_frequency(rig, tx, 145600000)
                || rig_set_mode(rig, RIG_VFO_OTHER, RIG_MODE_USB, 0)
                || expect_frequency(rig, tx, 145600000)
                || expect_frequency(rig, RIG_VFO_CURR, before)
                || peer->freq[0][rx] != before || peer->letter[0] != rx
                || peer->mode[0][!rx] != S_USB || peer->band)
        {
            fprintf(stderr, "Relative write lost Main %c selection\n", 'A' + rx);
            return 1;
        }
    }

    return 0;
}

static int check_split_while_tuning(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->split = 1;

    /* No history at open. The temporary selection may have moved RX. */
    if (expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145210000) != -RIG_ENAVAIL
            || peer->freq_writes || rig_set_vfo(rig, RIG_VFO_MAIN_A))
    {
        fprintf(stderr, "Unknown RX letter authorized a split write\n");
        return 1;
    }

    peer->fault = DUAL_DIAL_STEP;

    if (expect_frequency(rig, RIG_VFO_MAIN_B, 145200010)
            || !peer->injected || peer->letter[0]) { return 1; }

    peer->injected = 0;

    if (rig_set_freq(rig, RIG_VFO_MAIN_B, 145205000)
            || !peer->injected || peer->letter[0] || peer->freq_writes != 1
            || peer->freq[0][1] != 145205000) { return 1; }

    peer->fault = DUAL_KEY_AFTER_FREQ;
    int ret = rig_get_freq(rig, RIG_VFO_A, &freq);

    if (ret != -RIG_ENAVAIL || !peer->ptt || peer->letter[0]) { return 1; }

    peer->ptt = 0;
    peer->fault = DUAL_NORMAL;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145220000)
            || peer->freq[0][0] != 145100000
            || peer->freq[0][1] != 145220000) { return 1; }

    /* With equal Main frequencies a dial step can look like a switch.
     * Sub has no alternate readback to distinguish the two either. */
    const vfo_t targets[] = { RIG_VFO_MAIN_A, RIG_VFO_MAIN_B, RIG_VFO_SUB_B };

    if (rig_set_vfo(rig, RIG_VFO_SUB_A)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    for (int i = 0; i < 3; i++)
    {
        int rx = peer->freq[0][0];

        if (rig_set_split_freq(rig, RIG_VFO_CURR, rx)) { return 1; }

        peer->injected = 0;
        peer->fault = DUAL_DIAL_STEP;
        ret = rig_get_freq(rig, targets[i], &freq);
        peer->fault = DUAL_NORMAL;

        if (ret != -RIG_EPROTO || !peer->injected || peer->band
                || peer->letter[0] || peer->letter[1]
                || rig_set_split_freq(rig, RIG_VFO_CURR, 145215000)
                || peer->freq[0][0] != rx + (i == 0 ? 10 : 0)
                || peer->freq[0][1] != 145215000)
        {
            fprintf(stderr, "Ambiguous %s read lost RX\n", rig_strvfo(targets[i]));
            return 1;
        }
    }

    return 0;
}

static int check_interrupted_split(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON, RIG_VFO_MAIN_B))
    {
        return 1;
    }

    peer->switch_receiver = 1;
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;

    if (rig_get_freq(rig, RIG_VFO_MAIN_B, &freq) != -RIG_EPROTO
            || peer->panel_events_left || !peer->letter[0]) { return 1; }

    /* Returning to Main does not establish which letter receives. */
    peer->band = 0;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145550000) != -RIG_ENAVAIL
            || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_CW, 0) != -RIG_ENAVAIL
            || peer->freq_writes || peer->mode_writes
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145575000)
            || peer->freq[0][0] != 145100000 || peer->freq[0][1] != 145575000)
    {
        fprintf(stderr, "Interrupted letter restore redirected split\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_SUB_B)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    /* The radio can acknowledge a restore on the wrong receiver after
     * the last 07 D2 reply. The original rejection must survive cleanup. */
    peer->fault = DUAL_REFUSE_THEN_SWITCH;
    int ret = rig_set_freq(rig, RIG_VFO_MAIN_B, 145300000);
    peer->fault = DUAL_NORMAL;

    if (ret != -RIG_ERJCTED || peer->panel_events_left
            || !peer->band || !peer->letter[0]) { return 1; }

    peer->band = 0;
    return rig_set_split_freq(rig, RIG_VFO_CURR, 145650000) != -RIG_ENAVAIL
           || peer->freq[0][0] != 145100000
           || rig_set_vfo(rig, RIG_VFO_MAIN_A)
           || rig_set_split_freq(rig, RIG_VFO_CURR, 145650000)
           || peer->freq[0][1] != 145650000;
}

static int check_setting_exchange(RIG *rig, struct dual_peer *peer)
{
    peer->exchange_bands = 1;
    peer->panel_after_letter = 1;
    peer->panel_after_cmd = C_SET_VFO;

    for (int refused = 0; refused <= 1; refused++)
    {
        int flag;
        value_t level;

        if (rig_set_vfo(rig, RIG_VFO_SUB_A)
                || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

        peer->panel_events_left = 1;
        int ret = refused ? rig_get_level(rig, RIG_VFO_SUB_B, RIG_LEVEL_AF, &level)
                  : rig_get_func(rig, RIG_VFO_SUB_B, RIG_FUNC_DUAL_WATCH, &flag);

        int rx = peer->freq[0][0];
        int writes = peer->freq_writes;

        if (ret != (refused ? -RIG_ERJCTED : -RIG_EPROTO)
                || peer->panel_events_left || peer->band
                || rig_set_split_freq(rig, RIG_VFO_CURR, rx + 77000) != -RIG_ENAVAIL
                || peer->freq_writes != writes
                || rig_set_vfo(rig, RIG_VFO_MAIN_A)
                || rig_set_split_freq(rig, RIG_VFO_CURR, rx + 77000)
                || peer->freq[0][0] != rx || peer->freq[0][1] != rx + 77000)
        {
            fprintf(stderr, "Setting on an exchanged band lost RX (%d)\n", ret);
            return 1;
        }
    }

    return 0;
}

static int check_split_satellite_exit(RIG *rig, struct dual_peer *peer)
{
    const int commands[] = { C_SET_FREQ, C_SET_MODE };
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    for (int i = 0; i < 2; i++)
    {
        if (rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_SUB)
                || !peer->satmode) { return 1; }

        peer->panel_after_cmd = commands[i];
        peer->panel_events_left = 1;

        if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 435325000,
                                    RIG_MODE_PKTFM, 2) != -RIG_EPROTO
                || peer->panel_events_left || peer->satmode || peer->band
                || peer->mode_writes != i || peer->freq[1][0] != 435100000
                || peer->mode[1][0] != S_CW || peer->data[1][0]
                || expect_frequency(rig, RIG_VFO_SUB, 435100000))
        {
            fprintf(stderr, "Satellite exit redirected split after %02x\n",
                    commands[i]);
            return 1;
        }
    }

    if (rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_SUB))
    {
        return 1;
    }

    peer->fault = DUAL_IGNORE_DSP;
    int ret = rig_set_split_freq_mode(rig, RIG_VFO_CURR, 435425000,
                                      RIG_MODE_PKTUSB, 1800);
    peer->fault = DUAL_NORMAL;
    return ret != -RIG_EPROTO || peer->band || !peer->satmode
           || rig_set_split_freq_mode(rig, RIG_VFO_CURR, 435425000,
                                      RIG_MODE_PKTUSB, 1800) || peer->band;
}

static int check_split_pair(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    RIGPORT(rig)->retry = 2;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_after_cmd = C_SEND_SEL_FREQ;
    peer->panel_after_write = 1;
    peer->switch_letter = 1;
    peer->panel_events_left = 1;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145325000,
                                RIG_MODE_PKTUSB, 3) != -RIG_EPROTO
            || peer->panel_events_left || !peer->letter[0]
            || peer->freq[0][1] != 145325000 || peer->freq_writes != 1
            || peer->mode_writes || peer->split)
    {
        fprintf(stderr, "A/B switch separated split frequency and mode\n");
        return 1;
    }

    /* A change of focus alone leaves 25 and 26 on Main. */
    peer->switch_letter = 0;
    peer->switch_receiver = 1;
    peer->panel_events_left = 1;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145425000,
                                RIG_MODE_PKTUSB, 3)
            || peer->panel_events_left || !peer->band || !peer->split
            || peer->freq[0][0] != 145425000 || peer->mode[0][0] != S_USB
            || !peer->data[0][0] || peer->filter[0][0] != 3
            || peer->freq[0][1] != 145325000 || peer->mode[0][1] != S_LSB)
    {
        fprintf(stderr, "Receiver change disrupted a Main split pair\n");
        return 1;
    }

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145425000,
                                RIG_MODE_PKTUSB, 3)
            || peer->mode_writes != 1 || peer->freq_writes != 2
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                 RIG_VFO_CURR)) { return 1; }

    peer->switch_receiver = 0;
    peer->exchange_bands = 1;
    peer->panel_events_left = 1;
    int split_writes = peer->split_writes;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145525000, RIG_MODE_FM, 2)
            != -RIG_EPROTO || peer->panel_events_left
            || peer->freq[1][1] != 145525000 || peer->mode_writes != 1
            || peer->split_writes != split_writes + 1)
    {
        fprintf(stderr, "Split mode or cleanup followed an exchanged band\n");
        return 1;
    }

    /* The original band still has split enabled. A mode-only call
     * must leave it alone if it returns to Main during activation. */
    peer->panel_after_cmd = C_CTL_SPLT;
    peer->panel_after_write = 0;
    peer->panel_skip = 1;
    peer->panel_events_left = 1;
    return rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_FM, 2) != -RIG_EPROTO
           || peer->panel_events_left || !peer->split || peer->mode_writes != 1
           || peer->split_writes != split_writes + 2;
}

static int check_split_before_enable(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->panel_after_cmd = C_SEND_SEL_MODE;
    peer->exchange_bands = 1;
    peer->panel_events_left = 1;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145325000, RIG_MODE_FM, 1)
            != -RIG_EPROTO || peer->panel_events_left
            || peer->split_writes || peer->freq_writes || peer->mode_writes)
    {
        return 1;
    }

    /* No letter moved. After exchanging back, relative split is safe. */
    return rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG)
           || rig_set_split_freq(rig, RIG_VFO_CURR, 145325000)
           || peer->freq[0][0] != 145100000 || peer->freq[0][1] != 145325000;
}

static int check_equal_split(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_mode(rig, RIG_VFO_CURR, RIG_MODE_LSB, 1)) { return 1; }

    /* Both modes match and RX already has the requested frequency.
     * An A/B switch must stop the second write. */
    peer->split = 1;
    peer->panel_after_write = 1;
    peer->panel_after_cmd = C_SEND_SEL_MODE;
    peer->switch_letter = 1;
    peer->panel_events_left = 1;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145100000, RIG_MODE_FM, 2)
            != -RIG_EPROTO || peer->panel_events_left || !peer->split
            || peer->freq_writes || peer->freq[0][1] != 145200000
            || peer->mode[0][0] != S_LSB || peer->mode[0][1] != S_FM)
    {
        fprintf(stderr, "Matching RX frequency concealed an A/B switch\n");
        return 1;
    }

    /* Switch just after the intermediate frequency check. The new TX
     * already has the entire pair, but the old TX only got the mode. */
    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_mode(rig, RIG_VFO_CURR, RIG_MODE_PKTUSB, 3)) { return 1; }

    peer->panel_after_cmd = C_SEND_SEL_FREQ;
    peer->panel_after_write = 0;
    peer->panel_skip = 2;
    peer->panel_events_left = 1;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145100000, RIG_MODE_PKTUSB, 3)
            != -RIG_EPROTO || peer->panel_events_left || !peer->letter[0]
            || peer->freq[0][1] != 145200000 || !peer->data[0][1]) { return 1; }

    return rig_set_vfo(rig, RIG_VFO_MAIN_A)
           || rig_set_mode(rig, RIG_VFO_CURR, RIG_MODE_LSB, 1)
           || rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145100000,
                                      RIG_MODE_PKTUSB, 3)
           || peer->freq[0][1] != 145100000 || peer->mode[0][1] != S_USB
           || !peer->data[0][1] || peer->filter[0][1] != 3
           || peer->mode[0][0] != S_LSB || peer->data[0][0];
}

static int check_split_errors(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145300000, RIG_MODE_USB,
                                2400) != -RIG_ENAVAIL
            || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_FM, 9000) != -RIG_ENAVAIL
            || peer->split_writes || peer->freq_writes || peer->mode_writes)
    {
        fprintf(stderr, "Unsupported width caused a partial write\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_SUB) || rig_set_vfo(rig, RIG_VFO_A)) { return 1; }

    int selections = peer->band_selections;

    if (rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B) != -RIG_ENAVAIL
            || rig_set_split_freq(rig, RIG_VFO_CURR, 435300000) != -RIG_ENAVAIL
            || peer->band_selections != selections || !peer->band
            || peer->split_writes || peer->freq_writes
            || rig_set_vfo(rig, RIG_VFO_MAIN)) { return 1; }

    RIGPORT(rig)->retry = 2;
    peer->fault = DUAL_DUPLEX;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145300000) != -RIG_ENAVAIL
            || peer->split_writes || peer->freq_writes) { return 1; }

    peer->fault = DUAL_DROP_SPLIT_ACK;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145300000) != -RIG_ETIMEOUT
            || peer->split || peer->split_writes != 2 || peer->freq_writes)
    {
        fprintf(stderr, "Lost split ACK left split on or repeated activation\n");
        return 1;
    }

    peer->fault = DUAL_DROP_FREQ_ACK;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145300000) != -RIG_ETIMEOUT
            || peer->freq_writes != 1 || peer->split || peer->split_writes != 4
            || peer->freq[0][1] != 145300000) { return 1; }

    peer->fault = DUAL_REFUSE_MODE_WRITE;

    if (rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145310000, RIG_MODE_CW, 0)
            != -RIG_ERJCTED || peer->freq_writes != 2 || peer->mode_writes
            || peer->split || peer->split_writes != 6) { return 1; }

    peer->split = 1;
    peer->fault = DUAL_DROP_MODE_ACK;

    if (rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_FM, 7000) != -RIG_ETIMEOUT
            || !peer->split || peer->split_writes != 6 || peer->mode_writes != 1
            || peer->filter[0][1] != 3 || peer->mode[0][1] != S_FM)
    {
        fprintf(stderr, "Mode retry or cleanup changed an existing split\n");
        return 1;
    }

    return 0;
}

static int check_split_off(RIG *rig, struct dual_peer *peer)
{
    split_t split;
    vfo_t tx;

    for (int rx = 0; rx <= 1; rx++)
    {
        vfo_t main_rx = rx ? RIG_VFO_MAIN_B : RIG_VFO_MAIN_A;
        vfo_t main_tx = rx ? RIG_VFO_MAIN_A : RIG_VFO_MAIN_B;

        if (rig_set_split_vfo(rig, main_rx, RIG_SPLIT_ON, main_tx)
                || !peer->split || rig_set_vfo(rig, RIG_VFO_SUB_B)) { return 1; }

        int letters = peer->letter_selections;

        if (rx)
        {
            peer->fault = DUAL_REFUSE_MAIN;
            int ret = rig_set_split_vfo(rig, main_rx, RIG_SPLIT_OFF, main_tx);
            peer->fault = DUAL_NORMAL;

            if (ret != -RIG_ERJCTED || !peer->band || !peer->split) { return 1; }
        }

        if (rig_set_split_vfo(rig, rx ? RIG_VFO_CURR : main_rx,
                              RIG_SPLIT_OFF, main_tx)
                || peer->split || !peer->band || peer->letter[0] != rx
                || !peer->letter[1] || peer->letter_selections != letters
                || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) || split
                || rig_set_vfo(rig, RIG_VFO_MAIN)
                || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) || split)
        {
            fprintf(stderr, "Split off from Sub failed with Main %c\n", 'A' + rx);
            return 1;
        }
    }

    return 0;
}

static int check_panel_split(RIG *rig, struct dual_peer *peer)
{
    int failed = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON, RIG_VFO_MAIN_B)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)) { return 1; }

    peer->letter[0] = 1;
    failed |= expect_frequency(rig, RIG_VFO_TX, 145100000);
    peer->letter[0] = 0;
    peer->band = 1;
    peer->fault = DUAL_REFUSE_MAIN;

    if (rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_CW, 0) != -RIG_ERJCTED
            || peer->mode_writes || !peer->split || !peer->band) { return 1; }

    peer->fault = DUAL_NORMAL;
    peer->split = 0;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145400000) != -RIG_ENAVAIL
            || peer->freq_writes || peer->split_writes != 1 || peer->split
            || !peer->band || peer->freq[0][1] != 145200000)
    {
        fprintf(stderr, "Stale Main split authorized a write from Sub\n");
        failed = 1;
    }

    peer->band = 0;
    return failed || rig_set_split_freq(rig, RIG_VFO_CURR, 145410000)
           || !peer->split || peer->freq[0][1] != 145410000;
}

static int check_split(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    vfo_t tx;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON,
                          RIG_VFO_SUB_B) == RIG_OK
            || peer->split || peer->satmode || peer->band_selections
            || peer->letter_selections)
    {
        fprintf(stderr, "Unsupported split changed the panel\n");
        return 1;
    }

    peer->split = 1;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 145200000
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145300000) != RIG_OK
            || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_CW,
                                  RIG_PASSBAND_NOCHANGE) != RIG_OK
            || peer->freq[0][1] != 145300000 || peer->mode[0][1] != S_CW
            || peer->band_selections || peer->letter_selections
            || peer->split_writes || !peer->split)
    {
        fprintf(stderr, "Existing split needed a named VFO\n");
        return 1;
    }

    for (int rx = 0; rx <= 1; rx++)
    {
        freq_t target = rx ? 145400000 : 145300000;
        rmode_t tx_mode = rx ? RIG_MODE_CW : RIG_MODE_RTTY;

        if (rig_set_split_vfo(rig, rx ? RIG_VFO_MAIN_B : RIG_VFO_A,
                              RIG_SPLIT_ON, rx ? RIG_VFO_MAIN_A : RIG_VFO_B) != RIG_OK
                || !peer->split || peer->satmode || peer->letter[0] != rx
                || rig_set_vfo(rig, RIG_VFO_SUB) != RIG_OK
                || rig_set_split_freq_mode(rig, RIG_VFO_CURR, target,
                                           tx_mode, RIG_PASSBAND_NOCHANGE) != RIG_OK
                || peer->freq[0][!rx] != target || peer->mode[0][!rx] != (rx ? S_CW : S_RTTY)
                || peer->freq[0][rx] != (rx ? 145300000 : 145100000)
                || peer->freq_writes != rx + 1 || peer->mode_writes != rx + 2
                || rig_get_split_freq_mode(rig, RIG_VFO_CURR, &freq, &mode, &width)
                != RIG_OK || freq != target || mode != tx_mode
                || !peer->band || peer->letter[0] != rx)
        {
            fprintf(stderr, "Main split with RX on %c lost its target\n", 'A' + rx);
            return 1;
        }
    }

    int selections = peer->band_selections + peer->letter_selections;
    rig_set_cache_ptt(rig, RIG_PTT_ON);
    peer->ptt = 1;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 145525000
            || expect_frequency(rig, RIG_VFO_TX, 145525000)
            || selections != peer->band_selections + peer->letter_selections)
    {
        fprintf(stderr, "Keyed split read did not use the TX frequency\n");
        return 1;
    }

    rig_set_cache_ptt(rig, RIG_PTT_OFF);
    peer->ptt = 0;

    if (rig_set_vfo(rig, RIG_VFO_SUB_B) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_MAIN) != RIG_OK
            || rig_set_split_vfo(rig, RIG_VFO_MAIN, RIG_SPLIT_ON, RIG_VFO_SUB)
            != RIG_OK || !peer->satmode
            || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) != RIG_OK
            || split != RIG_SPLIT_ON || tx != RIG_VFO_SUB
            || rig_set_split_freq_mode(rig, RIG_VFO_CURR, 435400000,
                                       RIG_MODE_FM, 9000) != -RIG_ENAVAIL
            || peer->freq_writes != 2 || peer->mode_writes != 3
            || rig_set_split_freq_mode(rig, RIG_VFO_CURR, 435300000,
                                       RIG_MODE_LSB, RIG_PASSBAND_NOCHANGE) != RIG_OK
            || peer->freq[1][1] != 435200000 || peer->mode[1][1] != S_CWR
            || peer->freq[1][0] != 435100000 || peer->mode[1][0] != S_CW
            || rig_get_split_freq_mode(rig, RIG_VFO_CURR, &freq, &mode, &width)
            != RIG_OK || freq != 435300000 || mode != RIG_MODE_LSB || peer->band
            || !peer->letter[1])
    {
        fprintf(stderr, "Satellite split lost the selected Sub VFO\n");
        return 1;
    }

    RIGPORT(rig)->retry = 2;
    peer->fault = DUAL_DROP_FREQ_ACK;

    return rig_set_split_freq(rig, RIG_VFO_CURR, 435310000) != -RIG_ETIMEOUT
           || peer->freq_writes != 4 || peer->band
           || expect_frequency(rig, RIG_VFO_SUB, 435310000) || peer->band;
}

/* Satellite startup and panel changes adapted from DL2CC's PR #2431. */
static int check_satellite_open(RIG *rig, struct dual_peer *peer)
{
    powerstat_t power;
    peer->band = 1;
    peer->satmode = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_get_powerstat(rig, &power) != RIG_OK || power != RIG_POWER_ON
            || rig->caps->rig_open(rig) != RIG_OK || peer->band != 1
            || peer->band_selections || peer->letter_selections
            || expect_frequency(rig, RIG_VFO_MAIN, 145900000)
            || expect_frequency(rig, RIG_VFO_SUB, 435900000)
            || rig_set_freq(rig, RIG_VFO_SUB, 435300000) != RIG_OK
            || expect_frequency(rig, RIG_VFO_SUB, 435300000)
            || expect_frequency(rig, RIG_VFO_MAIN, 145900000)
            || peer->band != 1 || peer->sat_rejections || peer->freq_writes != 1)
    {
        fprintf(stderr, "Satellite startup or Sub tuning failed\n");
        return 1;
    }

    return 0;
}

static int expect_poll(RIG *rig, vfo_t vfo, int satellite, freq_t frequency,
                       rmode_t mode, pbwidth_t width)
{
    freq_t actual_freq = 0;
    rmode_t actual_mode = RIG_MODE_NONE;
    pbwidth_t actual_width = 0;
    split_t split = RIG_SPLIT_OFF;
    int satmode = 0;
    int ret = rig_get_vfo_info(rig, vfo, &actual_freq, &actual_mode,
                               &actual_width, &split, &satmode);

    if (ret == RIG_OK && actual_freq == frequency && actual_mode == mode
            && actual_width == width && satmode == satellite
            && split == (satellite ? RIG_SPLIT_ON : RIG_SPLIT_OFF))
    {
        return 0;
    }

    fprintf(stderr, "%s poll returned %d, %.0f %s %ld split %d satellite %d\n",
            rig_strvfo(vfo), ret, actual_freq, rig_strrmode(actual_mode),
            (long)actual_width, split, satmode);
    return 1;
}

static int check_letter_reads(RIG *rig, struct dual_peer *peer)
{
    static const struct
    {
        vfo_t letter, source;
        int band;
        freq_t freq;
        rmode_t mode;
        pbwidth_t width;
    } cases[] =
    {
        { RIG_VFO_A, RIG_VFO_MAIN_A, 1, 435100000, RIG_MODE_CW, 500 },
        { RIG_VFO_B, RIG_VFO_SUB_B, 0, 145200000, RIG_MODE_LSB, 2100 }
    };
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    int failed = 0;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        vfo_t source = cases[i].source, letter = cases[i].letter;
        rig_invalidate_cache(rig);

        if (rig_set_vfo(rig, source) || rig_get_freq(rig, source, &freq)
                || rig_get_mode(rig, source, &mode, &width)) { return 1; }

        peer->scanning = 1;
        int bands = peer->band_selections, letters = peer->letter_selections;
        peer->band = cases[i].band;
        int requests = peer->requests;
        split_t split;
        int satmode;
        freq_t unused_freq;
        rmode_t unused_mode;
        pbwidth_t unused_width;
        STATE(rig)->morse_busy = true;
        failed |= rig_get_freq(rig, letter, &unused_freq) != -RIG_ENAVAIL;
        failed |= rig_get_mode(rig, letter, &unused_mode, &unused_width) != -RIG_ENAVAIL;
        failed |= rig_get_vfo_info(rig, letter, &unused_freq, &unused_mode,
                                   &unused_width, &split, &satmode) != -RIG_ENAVAIL;
        STATE(rig)->morse_busy = false;
        failed |= peer->requests != requests;
        failed |= expect_poll(rig, letter, 0, 0, RIG_MODE_NONE, 0);

        /* The discarded attempt has a complete cache hit on the old band. */
        peer->band = !cases[i].band;
        failed |= expect_poll(rig, letter, 0, freq, mode, width);
        peer->switch_receiver = 1;
        peer->panel_after_cmd = C_SET_VFO;
        peer->panel_events_left = 1;
        failed |= expect_poll(rig, letter, 0, 0, RIG_MODE_NONE, 0);
        failed |= peer->panel_events_left || !peer->scanning
                  || bands != peer->band_selections || letters != peer->letter_selections;
        peer->scanning = 0;

        /* Prime each field separately so a live read cannot repair the
         * remembered receiver before the other field is exercised. */
        if (rig_set_vfo(rig, source) || rig_get_freq(rig, source, &freq)) { return 1; }

        peer->band = cases[i].band;
        failed |= expect_frequency(rig, letter, cases[i].freq);

        if (rig_set_vfo(rig, source)
                || rig_get_mode(rig, source, &mode, &width)) { return 1; }

        peer->band = cases[i].band;

        if (rig_get_mode(rig, letter, &mode, &width)
                || mode != cases[i].mode || width != cases[i].width)
        {
            fprintf(stderr, "%s used the previous receiver's mode or width\n",
                    rig_strvfo(letter));
            failed = 1;
        }
    }

    return failed;
}

static int check_letter_satellite(RIG *rig, struct dual_peer *peer)
{
    rmode_t mode;
    pbwidth_t width;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || expect_frequency(rig, RIG_VFO_MAIN_A, 145100000)) { return 1; }

    peer->satmode = 1;

    if (expect_frequency(rig, RIG_VFO_A, 145900000)
            || rig_get_mode(rig, RIG_VFO_A, &mode, &width)
            || mode != RIG_MODE_LSB) { return 1; }

    peer->satmode = 0;

    return rig_get_mode(rig, RIG_VFO_A, &mode, &width)
           || mode != RIG_MODE_USB || expect_frequency(rig, RIG_VFO_A, 145100000);
}

static int check_panel_poll(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    int satmode;
    peer->scanning = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_USB, 2400))
    {
        return 1;
    }

    peer->satmode = 1;

    if (expect_poll(rig, RIG_VFO_CURR, 1, 145900000, RIG_MODE_LSB, 2100))
    {
        return 1;
    }

    peer->satmode = 0;

    if (expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_USB, 2400)
            || !peer->scanning || peer->band_selections || peer->letter_selections)
    {
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (expect_frequency(rig, RIG_VFO_SUB, 435100000)
            || rig_get_mode(rig, RIG_VFO_SUB, &mode, &width)) { return 1; }

    peer->satmode = 1;
    peer->scanning = 1;
    int selections = peer->band_selections;

    peer->fault = DUAL_BAD_SAT;

    if (rig_get_vfo_info(rig, RIG_VFO_SUB, &freq, &mode, &width, &split,
                         &satmode) != -RIG_EPROTO) { return 1; }

    peer->fault = DUAL_NORMAL;

    if (expect_poll(rig, RIG_VFO_SUB, 1, 0, RIG_MODE_NONE, 0)
            || expect_poll(rig, RIG_VFO_SUB, 1, 0, RIG_MODE_NONE, 0)
            || peer->band_selections != selections || !peer->scanning
            || peer->letter_selections || peer->band) { return 1; }

    return expect_frequency(rig, RIG_VFO_SUB, 435900000) || peer->band;
}

static int check_mid_poll_change(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    int satmode;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->scanning = 1;
    peer->panel_after_cmd = C_CTL_SPLT;
    peer->panel_events_left = 1;

    if (expect_poll(rig, RIG_VFO_MAIN, 1, 145900000, RIG_MODE_LSB, 2100))
    {
        return 1;
    }

    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_events_left = 1;

    if (expect_poll(rig, RIG_VFO_MAIN, 0, 145100000, RIG_MODE_USB, 0))
    {
        return 1;
    }

    /* A current frequency read can succeed on either side of a change. */
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;

    if (expect_poll(rig, RIG_VFO_CURR, 1, 145900000, RIG_MODE_LSB, 2100))
    {
        return 1;
    }

    /* The mode reply can still belong to the old receiver configuration
     * when the filter width is read. */
    peer->panel_after_cmd = C_RD_MODE;
    peer->panel_events_left = 1;

    if (expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_USB, 2400)
            || peer->panel_events_left) { return 1; }

    peer->panel_events_left = 1;

    if (expect_poll(rig, RIG_VFO_CURR, 1, 145900000, RIG_MODE_LSB, 2100)
            || peer->panel_events_left) { return 1; }

    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 2;

    if (rig_get_vfo_info(rig, RIG_VFO_CURR, &freq, &mode, &width, &split,
                         &satmode) != -RIG_EPROTO || peer->panel_events_left)
    {
        fprintf(stderr, "Unstable satellite poll did not stop after one retry\n");
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    return expect_poll(rig, RIG_VFO_CURR, 1, 145900000, RIG_MODE_LSB, 2100)
           || peer->band_selections || peer->letter_selections || !peer->scanning
           || expect_frequency(rig, RIG_VFO_SUB, 435900000) || peer->band;
}

static int check_poll_target_change(RIG *rig, struct dual_peer *peer)
{
    const vfo_t targets[] = { RIG_VFO_MAIN_B, RIG_VFO_SUB_A, RIG_VFO_OTHER };
    int failed = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->scanning = 1;

    for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++)
    {
        peer->satmode = 0;
        /* otherVFO resolves relative to Main at the second 07 D2. */
        peer->panel_after_cmd = targets[i] == RIG_VFO_OTHER ? C_SET_VFO : C_CTL_SPLT;
        peer->panel_skip = targets[i] == RIG_VFO_OTHER;
        peer->panel_events_left = 1;
        failed |= expect_poll(rig, targets[i], 1, 0, RIG_MODE_NONE, 0);
        failed |= peer->panel_events_left;
        failed |= expect_poll(rig, targets[i], 1, 0, RIG_MODE_NONE, 0);
    }

    return failed || peer->band_selections || peer->letter_selections
           || !peer->scanning || peer->band;
}

static int check_mid_poll_receiver(RIG *rig, struct dual_peer *peer)
{
    peer->scanning = 1;
    peer->switch_receiver = 1;
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    int failed = expect_poll(rig, RIG_VFO_CURR, 0, 435100000, RIG_MODE_CW, 500);
    failed |= peer->panel_events_left;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 435100000, RIG_MODE_CW, 500);

    peer->band = 0;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_USB, 2400);

    /* Switch after the named receiver check, just before the current read.
     * A contaminated Main entry would survive even at timeout zero. */
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->band = 0;
    peer->satmode = 1;
    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_skip = 1;
    peer->panel_events_left = 1;
    failed |= expect_poll(rig, RIG_VFO_MAIN, 1, 0, RIG_MODE_NONE, 0);
    failed |= peer->panel_events_left;
    failed |= expect_poll(rig, RIG_VFO_MAIN, 1, 0, RIG_MODE_NONE, 0);
    failed |= expect_poll(rig, RIG_VFO_SUB, 1, 435900000, RIG_MODE_USB, 2400);
    peer->band = 0;
    failed |= expect_poll(rig, RIG_VFO_MAIN, 1, 145900000, RIG_MODE_LSB, 2100);
    return failed || peer->letter_selections || peer->band_selections
           || !peer->scanning || peer->freq_writes || peer->mode_writes;
}

static int check_poll_verification(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    int satmode;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;
    peer->fault_after_event = DUAL_BAD_SAT;

    if (rig_get_vfo_info(rig, RIG_VFO_CURR, &freq, &mode, &width, &split,
                         &satmode) != -RIG_EPROTO || peer->panel_events_left
            || peer->freq_reads != 1) { return 1; }

    /* An ordinary cache hit here would expose the unverified frequency. */
    peer->fault = DUAL_NORMAL;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (expect_frequency(rig, RIG_VFO_CURR, 145900000)) { return 1; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->fault = DUAL_REFUSE_MODE;

    if (rig_get_vfo_info(rig, RIG_VFO_CURR, &freq, &mode, &width, &split,
                         &satmode) != -RIG_ERJCTED) { return 1; }

    peer->fault = DUAL_NORMAL;
    return expect_poll(rig, RIG_VFO_CURR, 1, 145900000, RIG_MODE_LSB, 2100)
           || peer->band_selections || peer->letter_selections;
}

static int check_receiver_poll(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 1)) { return 1; }

    peer->scanning = 1;
    int selections = peer->band_selections;
    int letters = peer->letter_selections;

    if (expect_poll(rig, RIG_VFO_MAIN, 1, 145900000, RIG_MODE_LSB, 2100)
            || expect_poll(rig, RIG_VFO_A, 1, 145900000, RIG_MODE_LSB, 2100)
            || expect_poll(rig, RIG_VFO_SUB, 1, 0, RIG_MODE_NONE, 0)) { return 1; }

    peer->band = 1;

    if (expect_poll(rig, RIG_VFO_SUB, 1, 435900000, RIG_MODE_USB, 2400)
            || expect_poll(rig, RIG_VFO_B, 1, 435900000, RIG_MODE_USB, 2400))
    {
        return 1;
    }

    peer->satmode = 0;

    return expect_poll(rig, RIG_VFO_SUB, 0, 435100000, RIG_MODE_CW, 500)
           || peer->band_selections != selections || !peer->scanning
           || peer->letter_selections != letters || !peer->band;
}

static int check_satellite(RIG *rig, struct dual_peer *peer)
{
    int satmode, selections;
    rmode_t mode;
    pbwidth_t width;
    freq_t freq;
    peer->band = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (expect_frequency(rig, RIG_VFO_MAIN, 145100000)) { return 1; }

    peer->satmode = 1;

    if (expect_frequency(rig, RIG_VFO_MAIN, 145900000)
            || rig_set_freq(rig, RIG_VFO_MAIN, 145300000) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN, 145300000)
            || expect_frequency(rig, RIG_VFO_SUB, 435900000)
            || peer->sat_rejections != 1 || peer->freq_writes != 1
            || peer->band != 1 || peer->letter_selections)
    {
        fprintf(stderr, "Main frequency lost on satellite entry\n");
        return 1;
    }

    peer->satmode = 0;
    selections = peer->band_selections;

    if (rig_get_mode(rig, RIG_VFO_MAIN, &mode, &width) != RIG_OK
            || mode != RIG_MODE_USB || width != RIG_PASSBAND_NORMAL
            || peer->band_selections != selections)
    {
        fprintf(stderr, "Main mode switched receivers after satellite exit\n");
        return 1;
    }

    peer->satmode = 1;

    if (rig_get_mode(rig, RIG_VFO_MAIN, &mode, &width) != RIG_OK
            || mode != RIG_MODE_LSB || width != 2100 || peer->band != 1
            || peer->sat_rejections != 2)
    {
        fprintf(stderr, "Main mode lost on satellite entry\n");
        return 1;
    }

    peer->satmode = 0;

    if (rig_set_freq(rig, RIG_VFO_B, 435300000) != RIG_OK
            || peer->freq[1][0] != 435100000 || peer->freq[1][1] != 435300000)
    {
        fprintf(stderr, "Bare B still addressed Sub after satellite exit\n");
        return 1;
    }

    selections = peer->band_selections + peer->letter_selections;

    if (rig_get_func(rig, RIG_VFO_MAIN_B, RIG_FUNC_SATMODE, &satmode) != RIG_OK
            || satmode || rig_set_func(rig, RIG_VFO_MAIN_B, RIG_FUNC_SATMODE, 1)
            != RIG_OK || !peer->satmode
            || rig_get_func(rig, RIG_VFO_MAIN_B, RIG_FUNC_SATMODE, &satmode)
            != RIG_OK || !satmode
            || rig_set_func(rig, RIG_VFO_MAIN_B, RIG_FUNC_SATMODE, 0) != RIG_OK
            || peer->satmode
            || selections != peer->band_selections + peer->letter_selections)
    {
        fprintf(stderr, "Global SATMODE selected a VFO or failed\n");
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);
    peer->satmode = 1;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 435900000) { return 1; }

    peer->satmode = 0;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != RIG_FREQ_NONE) { return 1; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->satmode = 1;
    peer->fault = DUAL_BAD_SAT;

    if (rig_get_freq(rig, RIG_VFO_MAIN, &freq) != -RIG_EPROTO
            || peer->sat_rejections != 3
            || selections != peer->band_selections + peer->letter_selections)
    {
        fprintf(stderr, "Malformed SATMODE reply authorized a retry\n");
        return 1;
    }

    peer->fault = DUAL_NORMAL;
    peer->satmode = 0;

    return rig_set_vfo(rig, RIG_VFO_MAIN_B)
           || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 1)
           || !peer->satmode || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 0)
           || peer->satmode || expect_frequency(rig, RIG_VFO_MAIN_A, 145100000)
           || !peer->letter[0] || peer->band;
}

static int count_mode_event(RIG *rig, vfo_t vfo, rmode_t mode,
                            pbwidth_t width, rig_ptr_t arg)
{
    int *count = arg;
    (void)rig;
    (void)vfo;
    (void)mode;
    (void)width;
    (*count)++;
    return RIG_OK;
}

static int check_recovery(RIG *rig, struct dual_peer *peer)
{
    int events = 0;
    int watch;
    freq_t freq;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    /* Even with only currVFO known, a setting must restore the receiver. */
    if (rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_DUAL_WATCH, &watch) != RIG_OK
            || !peer->band_selections || peer->band)
    {
        fprintf(stderr, "Scoped setting left the wrong receiver active\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_SUB_B) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || rig_set_mode_callback(rig, count_mode_event, &events) != RIG_OK)
    {
        return 1;
    }

    /* The panel moved to Sub after Hamlib selected Main A. */
    peer->band = 1;
    int queries = peer->band_queries;

    if (rig_get_func(rig, RIG_VFO_MAIN_A, RIG_FUNC_DUAL_WATCH, &watch) != RIG_OK
            || peer->band_queries == queries || !peer->band)
    {
        fprintf(stderr, "Setting trusted a stale Main A selection\n");
        return 1;
    }

    peer->band = 0;
    peer->fault = DUAL_REFUSE_MODE;

    if (rig_set_mode(rig, RIG_VFO_SUB_A, RIG_MODE_USB, RIG_PASSBAND_NOCHANGE)
            != -RIG_ERJCTED || peer->mode_writes || !peer->letter[1] || peer->band)
    {
        fprintf(stderr, "Failed mode read disturbed the selected VFOs\n");
        return 1;
    }

    peer->fault = DUAL_ASYNC;

    if (expect_frequency(rig, RIG_VFO_SUB_A, 435100000)
            || !peer->injected || events || !peer->letter[1] || peer->band
            || expect_frequency(rig, RIG_VFO_SUB, 435200000)
            || events || peer->band)
    {
        fprintf(stderr, "Temporary Sub selection leaked or failed to recover\n");
        return 1;
    }

    peer->fault = DUAL_DUALWATCH_OFF;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) != -RIG_ERJCTED || peer->band
            || expect_frequency(rig, RIG_VFO_CURR, 145100000))
    {
        fprintf(stderr, "Sub selection with Dualwatch off disturbed Main\n");
        return 1;
    }

    int selections = peer->band_selections;
    peer->fault = DUAL_DROP_SUB_ACK;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) == RIG_OK || peer->band
            || peer->band_selections < selections + 2)
    {
        fprintf(stderr, "Lost Sub acknowledgement stranded the receiver\n");
        return 1;
    }

    peer->fault = DUAL_REFUSE_MAIN;

    if (rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_DUAL_WATCH, &watch) != -RIG_ERJCTED
            || !peer->band)
    {
        fprintf(stderr, "Setting hid a receiver restore failure\n");
        return 1;
    }

    peer->band = 0;

    if (rig_set_freq(rig, RIG_VFO_SUB, 435300000) != -RIG_ERJCTED
            || peer->freq_writes != 1 || peer->freq[1][1] != 435300000
            || !peer->band)
    {
        fprintf(stderr, "Rejected restore hid or replayed the Sub write\n");
        return 1;
    }

    peer->fault = DUAL_ASYNC;

    if (expect_frequency(rig, RIG_VFO_CURR, 435300000) || events != 1)
    {
        fprintf(stderr, "Ordinary transceive frame lost after failed restore\n");
        return 1;
    }

    peer->fault = DUAL_NORMAL;

    if (rig_set_vfo(rig, RIG_VFO_MAIN)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000) || peer->letter[0]
            || expect_frequency(rig, RIG_VFO_SUB_A, 435100000) || !peer->letter[1])
    {
        fprintf(stderr, "Receiver restore failure lost the A/B selections\n");
        return 1;
    }

    peer->fault = DUAL_BAD_BAND;
    int ret = rig_get_freq(rig, RIG_VFO_SUB_A, &freq);
    peer->fault = DUAL_NORMAL;

    if (ret != -RIG_EPROTO || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || peer->band || peer->letter[0]) { return 1; }

    return 0;
}

static int check_memory_selection(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_set_mem(rig, RIG_VFO_MAIN_A, 100)
            || !peer->memory[0]) { return 1; }

    /* Leave memory from the panel. A successful channel selection must
     * not mark the unchanged RX letter as an interrupted restoration. */
    peer->memory[0] = 0;

    if (rig_set_split_freq(rig, RIG_VFO_CURR, 145325000)
            || peer->freq[0][0] != 145100000
            || peer->freq[0][1] != 145325000) { return 1; }

    return rig_set_vfo(rig, RIG_VFO_SUB_A)
           || rig_set_mem(rig, RIG_VFO_MAIN_B, 100)
           || !peer->memory[0] || peer->memory[1] || !peer->band;
}

static int check_memory(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_vfo(rig, RIG_VFO_SUB) || rig_set_vfo(rig, RIG_VFO_MEM)
            || expect_frequency(rig, RIG_VFO_CURR, 435450000)) { return 1; }

    int selections = peer->band_selections;
    int queries = peer->band_queries;
    peer->band = 0;

    if (rig_get_freq(rig, RIG_VFO_MEM, &freq) != -RIG_ENAVAIL
            || peer->band_queries == queries
            || rig_set_freq(rig, RIG_VFO_MEM, 145300000) != -RIG_ENAVAIL
            || peer->freq_writes || peer->band_selections != selections
            || peer->memory[0] || !peer->memory[1] || peer->memory_selections != 1)
    {
        fprintf(stderr, "Explicit memory followed a receiver change\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MEM)
            || expect_frequency(rig, RIG_VFO_MEM, 145450000)) { return 1; }

    peer->memory[0] = 0;

    if (rig_set_mode(rig, RIG_VFO_MEM, RIG_MODE_CW, 0) != -RIG_ENAVAIL
            || rig_set_freq(rig, RIG_VFO_MEM, 145300000) != -RIG_ENAVAIL
            || rig_get_mode(rig, RIG_VFO_MEM, &mode, &width) != -RIG_ENAVAIL
            || peer->mode_writes || peer->freq_writes || peer->memory[0]
            || peer->freq[0][0] != 145100000 || peer->mode[0][0] != S_USB
            || peer->memory_selections != 2)
    {
        fprintf(stderr, "Explicit memory accessed a VFO after memory exit\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MEM)) { return 1; }

    peer->fault = DUAL_BAD_BAND;

    if (rig_set_freq(rig, RIG_VFO_MEM, 145300000) != -RIG_EPROTO) { return 1; }

    peer->fault = DUAL_NORMAL;

    if (rig_get_freq(rig, RIG_VFO_MEM, &freq) != -RIG_ENAVAIL
            || peer->freq_writes || peer->memory_selections != 3) { return 1; }

    if (rig_set_vfo(rig, RIG_VFO_MEM)
            || rig_vfo_op(rig, RIG_VFO_MEM, RIG_OP_XCHG) != -RIG_ENAVAIL
            || peer->exchanges || rig_vfo_op(rig, RIG_VFO_MEM, RIG_OP_TO_VFO)
            || peer->memory_transfers != 1) { return 1; }

    peer->band = 1;
    return rig_vfo_op(rig, RIG_VFO_MEM, RIG_OP_TO_VFO) != -RIG_ENAVAIL
           || rig_vfo_op(rig, RIG_VFO_MEM, RIG_OP_TO_VFO) != -RIG_ENAVAIL
           || peer->memory_transfers != 1 || peer->memory_selections != 4;
}

static int check_copy_after_open(RIG *rig, struct dual_peer *peer)
{
    return rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_CPY) || peer->band
           || peer->copies[1] != 1 || peer->letter_selections
           || peer->freq[1][1] != 435100000 || peer->mode[1][1] != S_CW
           || peer->freq[0][1] != 145200000
           || expect_frequency(rig, RIG_VFO_CURR, 145100000);
}

static int check_keyer_ack(RIG *rig, struct dual_peer *peer)
{
    RIGPORT(rig)->retry = 2;

    for (int voice = 0; voice <= 1; voice++)
    {
        for (int lost = 0; lost <= 1; lost++)
        {
            if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

            peer->fault = lost ? DUAL_DROP_SEND_ACK : DUAL_BAD_PTT_AFTER_SEND;
            int before = voice ? peer->voice[1] : peer->morse;
            int ret = voice ? rig_send_voice_mem(rig, RIG_VFO_SUB_A, 1)
                      : rig_send_morse(rig, RIG_VFO_SUB_A, "CQ");
            int sent = (voice ? peer->voice[1] : peer->morse) - before;

            if (ret != (lost ? -RIG_ETIMEOUT : RIG_OK) || sent != 1
                    || (!lost && (!peer->ptt || !peer->band)))
            {
                fprintf(stderr, "Keyer voice=%d lost=%d ret=%d sent=%d\n",
                        voice, lost, ret, sent);
                return 1;
            }

            ret = voice ? rig_stop_voice_mem(rig, RIG_VFO_SUB_A)
                  : rig_stop_morse(rig, RIG_VFO_SUB_A);
            if (ret || (!lost && !peer->band)) { return 1; }

            peer->fault = DUAL_NORMAL;
            peer->ptt = 0;
        }
    }

    peer->fault = DUAL_BAD_SECOND_ACK;
    peer->morse = 0;
    return rig_send_morse(rig, RIG_VFO_SUB_A,
                          "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != -RIG_EPROTO
           || peer->morse != 2;
}

static int check_keyer_restore(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_MAIN_B)
            || rig_set_vfo(rig, RIG_VFO_SUB)) { return 1; }

    peer->fault = DUAL_KEY_ON_SEND;
    int ret = rig_send_voice_mem(rig, RIG_VFO_MAIN_A, 1);

    if (ret != RIG_OK || !peer->ptt || peer->voice[0] != 1
            || peer->voice[1] || peer->band || peer->letter[0])
    {
        fprintf(stderr, "Voice playback restored a selection during TX\n");
        return 1;
    }

    peer->ptt = 0;

    if (rig_send_morse(rig, RIG_VFO_SUB_A, "E") || !peer->ptt
            || peer->morse != 1 || !peer->band) { return 1; }

    peer->fault = DUAL_NORMAL;
    peer->ptt = 0;
    return expect_frequency(rig, RIG_VFO_MAIN, 145100000) || !peer->band;
}

static int check_panel_controls(RIG *rig, struct dual_peer *peer)
{
    int failed = 0;
    rmode_t mode;
    pbwidth_t width;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    peer->band = 1;

    if (rig_get_mode(rig, RIG_VFO_CURR, &mode, &width)
            || mode != RIG_MODE_CW) { return 1; }

    peer->band = 0;

    if (rig_send_morse(rig, RIG_VFO_CURR, "E") != -RIG_EINVAL || peer->morse)
    {
        fprintf(stderr, "Cached CW mode authorized a Morse command\n");
        failed = 1;
    }

    peer->ptt = 1;

    if (rig_stop_morse(rig, RIG_VFO_SUB_B) || peer->morse_stops != 1
            || peer->letter_selections || peer->band_selections)
    {
        fprintf(stderr, "Named Morse stop attempted a selection during TX\n");
        failed = 1;
    }

    if (rig_set_freq(rig, RIG_VFO_SUB_B, 435300000) != -RIG_ENAVAIL
            || peer->band_selections || peer->letter_selections || peer->freq_writes)
    {
        fprintf(stderr, "Target selection during panel PTT\n");
        failed = 1;
    }

    peer->ptt = 2;

    if (rig_set_freq(rig, RIG_VFO_MAIN_B, 145300000) != -RIG_EPROTO
            || peer->letter_selections || peer->freq_writes) { return 1; }

    peer->ptt = 0;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->band = 1;

    if (rig_send_voice_mem(rig, RIG_VFO_MAIN_A, 1)
            || peer->voice[0] != 1 || peer->voice[1] || !peer->band)
    {
        fprintf(stderr, "Voice command used a stale receiver\n");
        failed = 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->band = 1;

    if (rig_scan(rig, RIG_VFO_MAIN_A, RIG_SCAN_MEM, 0)
            || peer->scan_starts[0] != 1 || peer->scan_starts[1] || !peer->band
            || !peer->memory[0] || peer->memory[1] || !peer->scanning)
    {
        fprintf(stderr, "Scan command used a stale receiver\n");
        failed = 1;
    }

    return failed || rig_scan(rig, RIG_VFO_MAIN, RIG_SCAN_STOP, 0)
           || !peer->band || peer->scanning || peer->scan_stops[0] != 1;
}

static int check_targeted_operations(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_vfo(rig, RIG_VFO_SUB_A) || rig_set_vfo(rig, RIG_VFO_MAIN_A)
            || rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG)
            || rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_CPY) || peer->band
            || peer->copies[1] != 1 || peer->freq[1][1] != 145100000
            || peer->mode[1][1] != S_USB
            || expect_frequency(rig, RIG_VFO_MAIN_B, 435200000)
            || expect_frequency(rig, RIG_VFO_CURR, 435100000))
    {
        fprintf(stderr, "Copy or named read lost the exchanged Main VFO\n");
        return 1;
    }

    peer->scanning = 1;

    if (rig_scan(rig, RIG_VFO_SUB, RIG_SCAN_STOP, 0)
            || peer->scan_stops[1] != 1 || peer->scanning || peer->band
            || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    peer->band = 1;

    if (rig_vfo_op(rig, RIG_VFO_MAIN_A, RIG_OP_CPY)
            || peer->copies[0] != 1 || peer->copies[1] != 1 || !peer->band
            || peer->freq[0][1] != 435100000 || peer->mode[0][1] != S_CW)
    {
        fprintf(stderr, "Copy trusted the receiver before a panel change\n");
        return 1;
    }

    return 0;
}

static int check_split_recovery(RIG *rig, struct dual_peer *peer)
{
    const vfo_t main_vfo[] = { RIG_VFO_MAIN_A, RIG_VFO_MAIN_B };

    for (int rx = 0; rx < 2; rx++)
    {
        vfo_t tx = main_vfo[!rx];
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL,
                                 rx ? HAMLIB_CACHE_ALWAYS : 0);

        if (rig_set_split_vfo(rig, main_vfo[rx], RIG_SPLIT_ON, tx)) { return 1; }

        int before = peer->freq[0][rx];
        peer->fault = DUAL_REFUSE_EXCHANGE;
        int ret = rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG);
        peer->fault = DUAL_NORMAL;

        if (ret != -RIG_ERJCTED || peer->band
                || expect_frequency(rig, tx, peer->freq[0][!rx])
                || rig_set_split_freq(rig, RIG_VFO_CURR, 145550000)
                || peer->letter[0] != rx || peer->freq[0][rx] != before
                || peer->freq[0][!rx] != 145550000)
        {
            fprintf(stderr, "Refused exchange redirected the next TX write\n");
            return 1;
        }

        peer->fault = DUAL_REFUSE_SPLIT;
        ret = rig_set_split_vfo(rig, main_vfo[rx], RIG_SPLIT_OFF, tx);
        peer->fault = DUAL_NORMAL;

        if (ret != -RIG_ERJCTED || !peer->split
                || expect_frequency(rig, tx, 145550000) || peer->letter[0] != rx
                || rig_set_vfo(rig, RIG_VFO_SUB)
                || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 0)
                || rig_set_split_freq(rig, RIG_VFO_CURR, 145575000)
                || !peer->split || !peer->band || peer->freq[0][rx] != before
                || peer->freq[0][!rx] != 145575000 || rig_set_vfo(rig, RIG_VFO_MAIN))
        {
            fprintf(stderr, "Refusal or unchanged SATMODE lost Main split\n");
            return 1;
        }

        split_t split;
        vfo_t role;

        if (rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG)
                || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &role) || split
                || rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG)
                || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &role)
                || !split || role != RIG_VFO_OTHER
                || expect_frequency(rig, tx, 145575000)
                || rig_set_split_freq(rig, RIG_VFO_CURR, 145600000)
                || peer->band || peer->letter[0] != rx || peer->freq[0][rx] != before
                || peer->freq[0][!rx] != 145600000)
        {
            fprintf(stderr, "Round-trip exchange redirected the next TX write\n");
            return 1;
        }

        if (rig_set_vfo(rig, RIG_VFO_SUB)) { return 1; }

        peer->fault = DUAL_DROP_SPLIT_OFF_ACK;
        ret = rig_set_split_vfo(rig, main_vfo[rx], RIG_SPLIT_OFF, tx);
        peer->fault = DUAL_NORMAL;

        if (ret != -RIG_ETIMEOUT || peer->split || !peer->band
                || expect_frequency(rig, tx, 145600000) || peer->letter[0] != rx
                || !peer->band || rig_set_split_freq(rig, RIG_VFO_CURR, 145650000)
                != -RIG_ENAVAIL || peer->freq[0][!rx] != 145600000)
        {
            fprintf(stderr, "Lost split-off ACK left a stale TX target\n");
            return 1;
        }
    }

    return 0;
}

static int check_split_after_exchange(RIG *rig, struct dual_peer *peer)
{
    /* The first Sub read can move its RX letter. Only that band needs
     * an explicit selection before it can take a relative split write. */
    if (expect_frequency(rig, RIG_VFO_SUB_B, 435200000)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145525000)
            || peer->freq[0][1] != 145525000
            || rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 435525000) != -RIG_ENAVAIL
            || peer->freq_writes != 1 || peer->freq[0][0] != 435100000
            || rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145550000)
            || peer->freq[0][1] != 145550000)
    {
        fprintf(stderr, "Split recovery did not follow the exchanged band\n");
        return 1;
    }

    peer->fault = DUAL_BAD_EXCHANGE_ACK;
    int ret = rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG);
    peer->fault = DUAL_NORMAL;

    return ret != -RIG_EPROTO
           || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_FM, 0) != -RIG_ENAVAIL
           || peer->mode_writes || rig_set_vfo(rig, RIG_VFO_MAIN_A)
           || rig_set_split_freq(rig, RIG_VFO_CURR, 435550000)
           || peer->freq[0][0] != 435100000 || peer->freq[0][1] != 435550000;
}

static int check_panel_exchange(RIG *rig, struct dual_peer *peer)
{
    const vfo_t targets[] = { RIG_VFO_SUB_B, RIG_VFO_MAIN_B };
    freq_t freq;
    peer->exchange_bands = 1;
    peer->panel_after_letter = 1;

    /* Exchange immediately after selection, between the samples, or
     * after both samples but before the saved letter is restored. */
    for (int i = 0; i < 6; i++)
    {
        vfo_t target = targets[i % 2];

        if (rig_set_vfo(rig, RIG_VFO_SUB_A)
                || rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

        peer->panel_after_cmd = i < 2 ? C_SET_VFO : C_RD_FREQ;
        peer->panel_skip = i >= 4;
        peer->panel_events_left = 1;

        if (rig_get_freq(rig, target, &freq) != -RIG_EPROTO
                || peer->panel_events_left) { return 1; }

        /* Bring the band with the interrupted selection to Main. */
        if (target == RIG_VFO_MAIN_B
                && rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG)) { return 1; }

        freq_t tx = peer->freq[0][0] + 77000;

        if (rig_set_split_freq(rig, RIG_VFO_CURR, tx) != -RIG_ENAVAIL
                || peer->freq_writes || peer->split_writes)
        {
            fprintf(stderr, "Panel exchange during %s redirected split\n",
                    rig_strvfo(target));
            return 1;
        }
    }

    return 0;
}

static int check_receiver_exchange(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_SUB_B)
            || rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON, RIG_VFO_MAIN_B)
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145525000))
    {
        return 1;
    }

    int letters = peer->letter_selections;

    if (rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG) || peer->band
            || expect_frequency(rig, RIG_VFO_CURR, 435200000)
            || rig_vfo_op(rig, RIG_VFO_SUB, RIG_OP_XCHG) || peer->band
            || expect_frequency(rig, RIG_VFO_CURR, 145100000)
            || peer->letter_selections != letters || peer->exchanges != 2)
    {
        fprintf(stderr, "Exchange failed to restore the receiver alone\n");
        return 1;
    }

    if (expect_frequency(rig, RIG_VFO_MAIN_B, 145525000)
            || peer->letter[0] || !peer->letter[1]
            || rig_set_vfo(rig, RIG_VFO_SUB_A) || rig_set_vfo(rig, RIG_VFO_MAIN_B))
    {
        return 1;
    }

    peer->fault = DUAL_BAD_EXCHANGE_ACK;

    if (rig_vfo_op(rig, RIG_VFO_SUB_B, RIG_OP_XCHG) != -RIG_EPROTO
            || peer->band || peer->exchanges != 3 || !peer->letter[0]
            || !peer->letter[1])
    {
        fprintf(stderr, "Malformed exchange ACK treated as a refusal\n");
        return 1;
    }

    peer->fault = DUAL_NORMAL;

    if (rig_set_vfo(rig, RIG_VFO_SUB_A) || rig_set_vfo(rig, RIG_VFO_MAIN_B))
    {
        return 1;
    }

    peer->fault = DUAL_DROP_EXCHANGE_ACK;

    if (rig_vfo_op(rig, RIG_VFO_SUB_B, RIG_OP_XCHG) != -RIG_ETIMEOUT
            || peer->band || peer->exchanges != 4 || !peer->letter[0]
            || !peer->letter[1] || expect_frequency(rig, RIG_VFO_CURR, 145525000))
    {
        fprintf(stderr, "Lost exchange ACK restored a pre-exchange letter\n");
        return 1;
    }

    return 0;
}

static int check_exchange(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_vfo(rig, RIG_VFO_SUB_B) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG) != RIG_OK
            || expect_frequency(rig, RIG_VFO_CURR, 435200000)
            || expect_frequency(rig, RIG_VFO_MAIN_A, 435100000)
            || expect_frequency(rig, RIG_VFO_CURR, 435200000)
            || !peer->letter[0] || peer->letter[1])
    {
        fprintf(stderr, "Exchange retained pre-exchange data or selection\n");
        return 1;
    }

    if (rig_set_freq(rig, RIG_VFO_MAIN_B, 145300000) != -RIG_ERJCTED
            || peer->exchanges != 1
            || rig_set_freq(rig, RIG_VFO_CURR, 145300000) != RIG_OK
            || peer->exchanges != 2 || peer->letter[0]
            || expect_frequency(rig, RIG_VFO_CURR, 145300000)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000) || peer->letter[0])
    {
        fprintf(stderr, "Cross-band retry did not respect current VFO\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK) { return 1; }

    peer->fault = DUAL_REFUSE_FREQ;

    if (rig_set_freq(rig, RIG_VFO_CURR, 145400000) != -RIG_ERJCTED
            || peer->exchanges != 2
            || rig_set_freq(rig, RIG_VFO_CURR, 435400000) != -RIG_ERJCTED
            || peer->exchanges != 4 || peer->letter[0]
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || expect_frequency(rig, RIG_VFO_CURR, 145300000))
    {
        fprintf(stderr, "Rejected tuning left the bands exchanged\n");
        return 1;
    }

    peer->fault = DUAL_DROP_EXCHANGE_ACK;
    RIGPORT(rig)->retry = 1;

    if (rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG) != -RIG_ETIMEOUT
            || peer->exchanges != 5 || expect_frequency(rig, RIG_VFO_CURR, 435200000))
    {
        fprintf(stderr, "Lost exchange ACK caused a replay or stale read\n");
        return 1;
    }

    return 0;
}

static int check_dual_rig(rig_model_t model,
                          int (*check)(RIG *, struct dual_peer *))
{
    struct dual_peer peer = { 0 };
    pthread_t thread;
    int sockets[2];
    int failed = 1;
    RIG *rig = rig_init(model);

    if (!rig) { return 1; }

    if (open_test_connection(sockets) != 0) { goto cleanup; }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_dual_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        goto cleanup;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;
    ((struct icom_priv_data *) STATE(rig)->priv)->serial_USB_echo_off = 1;
    STATE(rig)->comm_state = 1;

    failed = check(rig, &peer);
    stop_test_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    failed |= peer.invalid_target;

cleanup:

    if (failed) { fprintf(stderr, "%s CI-V routing failed\n", rig->caps->model_name); }

    rig_cleanup(rig);
    return failed;
}

static int expect_status(RIG *rig, struct dual_peer *peer, const char *rows)
{
    char info[1024] = { 0 }, expected[1024];
    int length = snprintf(expected, sizeof(expected),
                          "%sRig=%s\nApp=%s\nVersion=20241103 1.1.0\nModel=%u\n",
                          rows, rig->caps->model_name, STATE(rig)->client_version,
                          rig->caps->rig_model);

    if (length < 0 || (size_t)length + 16 > sizeof(expected)) { return 1; }

    unsigned long crc = CRC32_function((const uint8_t *)expected, length);
    snprintf(expected + length, sizeof(expected) - length, "CRC=0x%08lx\n", crc);

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || strcmp(info, expected) || peer->band_selections
            || peer->letter_selections || peer->memory_selections
            || peer->exchanges || peer->split_writes || peer->sat_rejections)
    {
        fprintf(stderr, "Unexpected or intrusive status poll:\n%s", info);
        return 1;
    }

    return 0;
}

static int check_named_routing_change(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    int failed = 0;
    peer->band = 1;
    peer->fault = DUAL_SWITCH_AFTER_MAIN;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_B) != -RIG_EPROTO
            || peer->injected != 1 || peer->letter_selections)
    {
        fprintf(stderr, "Main selection changed the Sub letter\n");
        failed = 1;
    }

    peer->fault = DUAL_NORMAL;

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A)) { return 1; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    /* Switch after the alternate Main probe has already succeeded. */
    peer->panel_after_cmd = C_SEND_SEL_FREQ;
    peer->panel_events_left = 1;

    if (rig_get_freq(rig, RIG_VFO_MAIN_A, &freq) != -RIG_EPROTO
            || peer->panel_events_left || !peer->satmode)
    {
        fprintf(stderr, "Named read crossed a satellite transition\n");
        failed = 1;
    }

    peer->satmode = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    return failed || expect_frequency(rig, RIG_VFO_MAIN_A, 145100000);
}

static int check_poll_while_tuning(RIG *rig, struct dual_peer *peer)
{
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    peer->fault = DUAL_TUNING;

    if (expect_poll(rig, RIG_VFO_CURR, 0, 145100010, RIG_MODE_USB, 2400)
            || peer->injected != 2 || peer->freq_reads != 1) { return 1; }

    return expect_status(rig, peer,
                         "VFO=currVFO Freq=145100030 Mode=USB Width=2400 RX=1 TX=1\n"
                         "VFO=otherVFO Freq=145200000 Mode=LSB Width=0 RX=0 TX=0\n"
                         "Split=0 SatMode=0\n")
           || peer->injected != 4;
}

static int check_poll_letter_change(RIG *rig, struct dual_peer *peer)
{
    int failed = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->switch_letter = 1;
    peer->scanning = 1;
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 145200000, RIG_MODE_LSB, 2100);
    failed |= peer->panel_events_left;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    failed |= expect_frequency(rig, RIG_VFO_CURR, 145200000);

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->panel_after_cmd = C_SEND_SEL_MODE;
    peer->panel_events_left = 1;
    failed |= expect_status(rig, peer,
                            "VFO=currVFO Freq=145100000 Mode=USB Width=2400 RX=1 TX=1\n"
                            "VFO=otherVFO Freq=145200000 Mode=LSB Width=0 RX=0 TX=0\n"
                            "Split=0 SatMode=0\n");
    failed |= peer->panel_events_left || !peer->scanning;

    peer->switch_letter = 0;
    peer->exchange_bands = 1;
    peer->panel_after_cmd = C_RD_FREQ;
    peer->panel_events_left = 1;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 435100000, RIG_MODE_CW, 500);
    failed |= peer->panel_events_left;
    peer->panel_events_left = 1;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_USB, 2400);
    failed |= peer->panel_events_left;
    peer->exchange_bands = 0;
    peer->switch_letter = 1;

    /* Frequency alone cannot distinguish two registers tuned alike. */
    if (rig_set_freq(rig, RIG_VFO_OTHER, 145100000)) { return 1; }

    peer->panel_after_cmd = C_RD_MODE;
    peer->panel_events_left = 1;
    failed |= expect_poll(rig, RIG_VFO_CURR, 0, 145100000, RIG_MODE_LSB, 2100);
    return failed || peer->panel_events_left;
}

static int check_status(RIG *rig, struct dual_peer *peer)
{
    const char *simplex =
        "VFO=currVFO Freq=145100000 Mode=USB Width=2400 RX=1 TX=1\n"
        "VFO=otherVFO Freq=145200000 Mode=LSB Width=0 RX=0 TX=0\n"
        "Split=0 SatMode=0\n";

    peer->scanning = 1;
    peer->band = 1;

    if (expect_frequency(rig, RIG_VFO_CURR, 435100000)) { return 1; }

    peer->band = 0;

    if (expect_status(rig, peer, simplex) || !peer->band_queries) { return 1; }

    int requests = peer->requests;

    if (expect_status(rig, peer, simplex) || peer->requests != requests
            || !peer->scanning) { return 1; }

    const char *satellite =
        "VFO=currVFO Freq=145900000 Mode=LSB Width=2100 RX=1 TX=0\n"
        "VFO=otherVFO Freq=0 Mode=None Width=0 RX=0 TX=1\n"
        "Split=1 SatMode=1\n";

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->panel_after_cmd = C_SEND_SEL_MODE;
    peer->panel_events_left = 1;

    if (expect_status(rig, peer, satellite) || peer->panel_events_left) { return 1; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    requests = peer->requests;

    if (expect_status(rig, peer, satellite) || peer->requests != requests)
    {
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->panel_after_cmd = C_SET_VFO;
    peer->panel_events_left = 1;

    if (expect_status(rig, peer, simplex) || peer->panel_events_left
            || !peer->scanning) { return 1; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    peer->scanning = 0;

    if (rig_set_freq(rig, RIG_VFO_OTHER, 145300000) != RIG_OK
            || expect_status(rig, peer,
                             "VFO=currVFO Freq=145100000 Mode=USB Width=2400 RX=1 TX=1\n"
                             "VFO=otherVFO Freq=145300000 Mode=LSB Width=0 RX=0 TX=0\n"
                             "Split=0 SatMode=0\n")) { return 1; }

    if (rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 1) != RIG_OK)
    {
        return 1;
    }

    if (expect_status(rig, peer, satellite)) { return 1; }

    requests = peer->requests;

    if (expect_status(rig, peer, satellite) || peer->requests != requests)
    {
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    peer->band = 1;

    if (expect_status(rig, peer,
                      "VFO=currVFO Freq=435900000 Mode=USB Width=2400 RX=0 TX=1\n"
                      "VFO=otherVFO Freq=0 Mode=None Width=0 RX=1 TX=0\n"
                      "Split=1 SatMode=1\n")) { return 1; }

    peer->fault = DUAL_BAD_BAND;

    if (expect_status(rig, peer,
                      "VFO=currVFO Freq=435900000 Mode=USB Width=2400 RX=0 TX=0\n"
                      "VFO=otherVFO Freq=0 Mode=None Width=0 RX=0 TX=0\n"
                      "Split=1 SatMode=1\n")) { return 1; }

    peer->fault = DUAL_NORMAL;
    peer->satmode = 0;

    if (expect_status(rig, peer,
                      "VFO=currVFO Freq=435100000 Mode=CW Width=500 RX=0 TX=0\n"
                      "VFO=otherVFO Freq=0 Mode=None Width=0 RX=0 TX=0\n"
                      "Split=0 SatMode=0\n")) { return 1; }

    peer->band = 0;
    peer->split = 1;
    peer->letter[0] = 1;

    if (expect_status(rig, peer,
                      "VFO=currVFO Freq=145300000 Mode=LSB Width=2100 RX=1 TX=0\n"
                      "VFO=otherVFO Freq=145100000 Mode=USB Width=0 RX=0 TX=1\n"
                      "Split=1 SatMode=0\n")) { return 1; }

    peer->fault = DUAL_BAD_BAND;

    if (expect_status(rig, peer,
                      "VFO=currVFO Freq=145300000 Mode=LSB Width=2100 RX=0 TX=0\n"
                      "VFO=otherVFO Freq=0 Mode=None Width=0 RX=0 TX=0\n"
                      "Split=0 SatMode=0\n")) { return 1; }

    /* A partial status with no receiver identity cannot seed currVFO. */
    peer->fault = DUAL_NORMAL;
    peer->band = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    return expect_frequency(rig, RIG_VFO_CURR, 435100000);
}

static int check_open(int memory)
{
    struct dual_peer peer =
    {
        .letter = { 1, 1 }, .memory = { memory, 0 }, .scanning = !memory
    };
    char info[1024] = { 0 };
    RIG *rig = rig_init(RIG_MODEL_IC9700);
    pthread_t thread;
    int failed = 1;
    int port;
    freq_t freq;
    powerstat_t power;

    if (!rig) { return 1; }

    port = dual_listen(&peer);

    if (port < 0) { goto cleanup; }

    if (pthread_create(&thread, NULL, run_dual_peer, &peer) != 0)
    {
        close_test_socket(peer.listener);
        goto cleanup;
    }

    snprintf(RIGPORT(rig)->pathname, sizeof(RIGPORT(rig)->pathname),
             "127.0.0.1:%d", port);
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;

    if (rig_open(rig) != RIG_OK) { goto stop; }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, memory ? "Freq=145450000" : "Freq=145200000")
            || (memory && rig_get_freq(rig, RIG_VFO_MAIN_B, &freq) != -RIG_ENAVAIL)
            || peer.letter_selections || peer.band_selections || peer.exchanges
            || peer.memory[0] != memory || peer.scanning != !memory
            || peer.freq_writes || peer.mode_writes || peer.invalid_target)
    {
        fprintf(stderr, "Open or poll disturbed the panel (memory %d): %s\n",
                memory, info);
        goto close;
    }

    if (!memory)
    {
        if (rig_set_split_freq(rig, RIG_VFO_CURR, 145310000) != RIG_OK
                || peer.freq[0][0] != 145310000 || peer.freq[0][1] != 145200000
                || !peer.letter[0] || !peer.split || !peer.scanning
                || peer.letter_selections || peer.band_selections)
        {
            fprintf(stderr, "Fresh split changed the receiving VFO\n");
            goto close;
        }
    }

    if (memory)
    {
        peer.fault = DUAL_BLANK_MEMORY;

        if (expect_frequency(rig, RIG_VFO_CURR, RIG_FREQ_NONE)
                || rig_get_powerstat(rig, &power) != RIG_OK || power != RIG_POWER_ON)
        {
            fprintf(stderr, "Blank memory treated as a missing radio\n");
            goto close;
        }

        peer.fault = DUAL_NORMAL;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (expect_frequency(rig, RIG_VFO_CURR, memory ? 145450000 : 145200000))
    {
        goto close;
    }

    peer.fault = DUAL_UNPLUGGED;

    if (rig_get_powerstat(rig, &power) != -RIG_ETIMEOUT || power != RIG_POWER_OFF)
    {
        fprintf(stderr, "Power probe reused cached frequency\n");
        goto close;
    }

    failed = 0;
close:
    peer.fault = DUAL_NORMAL;
    rig_close(rig);
stop:
    pthread_join(thread, NULL);
    close_test_socket(peer.listener);
cleanup:
    rig_cleanup(rig);
    return failed;
}

int main(void)
{
    static const struct
    {
        vfo_t vfo;
        const char *name;
        unsigned char scope;
    } cases[] =
    {
        { RIG_VFO_MAIN_A, "MAIN_A", 0x00 },
        { RIG_VFO_MAIN_B, "MAIN_B", 0x00 },
        { RIG_VFO_SUB_A,  "SUB_A",  0x01 },
        { RIG_VFO_SUB_B,  "SUB_B",  0x01 },
    };
    /* 27 15 <scope> <span/2 in BCD>: 50 kHz goes on the wire as 25 kHz */
    unsigned char span_set[] = { 0x27, 0x15, 0x00, 0x00, 0x50, 0x02, 0x00, 0x00 };
    unsigned char span_read[] = { 0x27, 0x15, 0x00 };
    size_t set_mark[4], read_mark[4];
    static const unsigned char select_vfo_b[] = { 0x07, 0x01 };
    static const unsigned char read_satmode[] = { 0x16, 0x5a };
    static const unsigned char read_band[] = { 0x07, 0xd2 };
    static const unsigned char read_frequency[] = { 0x03 };
    size_t vfo_b_mark, split_set_mark, split_read_mark;
    size_t sub_split_set_mark, sub_split_read_mark;
    static const struct
    {
        int reply;
        const char *name;
        int error;
    } lookups[] =
    {
        { BAND_REFUSE, "refused", -RIG_ERJCTED },
        { BAND_SILENT, "unanswered", -RIG_ETIMEOUT },
    };
    size_t lookup_set_mark[2], lookup_read_mark[2], lookup_end_mark[2];
    int lookup_set_ret[2], lookup_read_ret[2];
    vfo_t vfo_after_b = RIG_VFO_NONE, sub_vfo_after_b = RIG_VFO_NONE;
    int sockets[2];
    pthread_t thread;
    struct peer_case test = { .fd = -1, .frame_count = 0 };
    struct icom_priv_data *priv;
    value_t span;
    RIG *rig;
    size_t i;
    int failed = 0;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

#endif

    rig_register(&ic9700_caps);
    ic9700net_init_caps();
    rig_register(&ic9700net_caps);
    failed |= check_open(0);
    failed |= check_open(1);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_routing);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_routing);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_mode_target);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_named_receiver_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_named_receiver_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_relative);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_relative);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_relative_recovery);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_relative_recovery);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_after_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_after_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_panel_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_panel_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_receiver_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_receiver_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_copy_after_open);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_copy_after_open);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_targeted_operations);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_targeted_operations);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_recovery);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_recovery);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_setting_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_setting_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_satellite_exit);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_satellite_exit);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_pair);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_pair);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_before_enable);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_before_enable);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_equal_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_equal_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_errors);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_errors);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_off);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_off);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_panel_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_panel_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_panel_controls);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_keyer_restore);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_keyer_restore);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_keyer_ack);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_keyer_ack);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_interrupted_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_interrupted_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_split_while_tuning);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split_while_tuning);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_named_letter_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_named_letter_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_named_writes);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_named_writes);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_named_routing_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_named_routing_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_poll_while_tuning);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_poll_while_tuning);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_panel_controls);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_recovery);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_memory_selection);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_memory_selection);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_memory);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_memory);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_satellite_open);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_letter_reads);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_letter_reads);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_letter_satellite);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_letter_satellite);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_panel_poll);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_panel_poll);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_mid_poll_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_mid_poll_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_poll_target_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_poll_target_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_mid_poll_receiver);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_mid_poll_receiver);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_poll_verification);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_poll_letter_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_poll_letter_change);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_poll_verification);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_receiver_poll);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_receiver_poll);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_satellite);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_satellite);
    failed |= check_dual_rig(RIG_MODEL_IC9700, check_status);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, check_status);
    rig = rig_init(RIG_MODEL_IC9700);

    if (rig == NULL)
    {
        fprintf(stderr, "rig_init failed\n");
        return 1;
    }

    if (open_test_connection(sockets) != 0)
    {
        fprintf(stderr, "test socket setup failed\n");
        rig_cleanup(rig);
        return 1;
    }

    test.fd = sockets[1];
    test.rig_addr = ((const struct icom_priv_caps *) ic9700_caps.priv)->re_civ_addr;

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;
    priv = (struct icom_priv_data *) STATE(rig)->priv;
    priv->serial_USB_echo_off = 1;
    STATE(rig)->comm_state = 1;

    for (i = 0; i < 4; i++)
    {
        rig_set_current_vfo_state(rig, cases[i].vfo);
        span.i = 50000;
        set_mark[i] = test.frame_count;
        rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, span);
        read_mark[i] = test.frame_count;
        rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, &span);
    }

    /*
     * With ordinary split on, selecting VFO B checks SATMODE, sends 07 01
     * and records a bare RIG_VFO_B: VFO B of whichever band the rig
     * has selected, which only the rig knows.  The scope byte has to come
     * from 07 D2 then: Main at first, Sub once SUB_B has been selected.
     */
    rig_set_current_vfo_state(rig, RIG_VFO_CURR);
    rig_set_cache_split(rig, RIG_SPLIT_ON, RIG_VFO_CURR);
    vfo_b_mark = test.frame_count;
    rig_set_vfo(rig, RIG_VFO_B);
    vfo_after_b = rig_get_current_vfo_state(rig);
    span.i = 50000;
    split_set_mark = test.frame_count;
    rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, span);
    split_read_mark = test.frame_count;
    rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, &span);

    rig_set_vfo(rig, RIG_VFO_SUB_B);
    rig_set_vfo(rig, RIG_VFO_B);
    sub_vfo_after_b = rig_get_current_vfo_state(rig);
    span.i = 50000;
    sub_split_set_mark = test.frame_count;
    rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, span);
    sub_split_read_mark = test.frame_count;
    rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_SPECTRUM_SPAN, &span);

    /*
     * Still a bare B on the Sub band: if 07 D2 is refused or not answered,
     * nothing tells which scope it is, so the scope command must fail with
     * that error instead of going to a guessed one.
     */
    for (i = 0; i < 2; i++)
    {
        test.band_reply = lookups[i].reply;
        span.i = 50000;
        lookup_set_mark[i] = test.frame_count;
        lookup_set_ret[i] = rig_set_level(rig, RIG_VFO_CURR,
                                          RIG_LEVEL_SPECTRUM_SPAN, span);
        lookup_read_mark[i] = test.frame_count;
        lookup_read_ret[i] = rig_get_level(rig, RIG_VFO_CURR,
                                           RIG_LEVEL_SPECTRUM_SPAN, &span);
        lookup_end_mark[i] = test.frame_count;
    }

    stop_test_peer(sockets, thread);

    /*
     * rig_set_vfo() ends with a frequency read the peer refuses, so its
     * return value says nothing here; the selection frame and the VFO it
     * recorded do.
     */
    if (!frame_is(&test, vfo_b_mark, read_satmode, sizeof(read_satmode))
            || !frame_is(&test, vfo_b_mark + 1, select_vfo_b, sizeof(select_vfo_b))
            || vfo_after_b != RIG_VFO_B)
    {
        size_t f, b;

        fprintf(stderr, "set_vfo B with split on did not select VFO B with"
                " 07 01 and record it as VFOB (current %s)\n",
                rig_strvfo(vfo_after_b));

        for (f = vfo_b_mark; f < split_set_mark && f < test.frame_count; f++)
        {
            fprintf(stderr, "  sent:");

            for (b = 0; b < test.frame_len[f]; b++)
            {
                fprintf(stderr, " %02x", test.frames[f][b]);
            }

            fprintf(stderr, "\n");
        }

        failed = 1;
    }

    if (sub_vfo_after_b != RIG_VFO_B)
    {
        fprintf(stderr, "set_vfo B after SUB_B with split on recorded %s,"
                " not VFOB\n", rig_strvfo(sub_vfo_after_b));
        failed = 1;
    }

    span_set[2] = 0x00;
    span_read[2] = 0x00;

    if (!frame_is(&test, split_set_mark, read_band, sizeof(read_band))
            || !frame_is(&test, split_set_mark + 1, span_set, sizeof(span_set)))
    {
        fprintf(stderr, "set_level SPECTRUM_SPAN CURR with VFOB selected in"
                " split on Main did not send 07 D2, then 27 15 00\n");
        failed = 1;
    }

    if (!frame_is(&test, split_read_mark, read_band, sizeof(read_band))
            || !frame_is(&test, split_read_mark + 1, span_read, sizeof(span_read)))
    {
        fprintf(stderr, "get_level SPECTRUM_SPAN CURR with VFOB selected in"
                " split on Main did not send 07 D2, then 27 15 00\n");
        failed = 1;
    }

    span_set[2] = 0x01;
    span_read[2] = 0x01;

    if (!frame_is(&test, sub_split_set_mark, read_band, sizeof(read_band))
            || !frame_is(&test, sub_split_set_mark + 1, span_set, sizeof(span_set)))
    {
        fprintf(stderr, "set_level SPECTRUM_SPAN CURR with VFOB selected in"
                " split after SUB_B did not send 07 D2, then 27 15 01\n");
        failed = 1;
    }

    if (!frame_is(&test, sub_split_read_mark, read_band, sizeof(read_band))
            || !frame_is(&test, sub_split_read_mark + 1, span_read,
                         sizeof(span_read)))
    {
        fprintf(stderr, "get_level SPECTRUM_SPAN CURR with VFOB selected in"
                " split after SUB_B did not send 07 D2, then 27 15 01\n");
        failed = 1;
    }

    for (i = 0; i < 2; i++)
    {
        size_t expected_frames = lookups[i].reply == BAND_REFUSE ? 2 : 1;
        const char *sequence = expected_frames == 2 ? "07 D2, 03" : "07 D2";

        if (lookup_set_ret[i] != lookups[i].error
                || lookup_read_mark[i] != lookup_set_mark[i] + expected_frames
                || !frame_is(&test, lookup_set_mark[i], read_band, sizeof(read_band))
                || (expected_frames == 2
                    && !frame_is(&test, lookup_set_mark[i] + 1,
                                 read_frequency, sizeof(read_frequency))))
        {
            fprintf(stderr, "set_level SPECTRUM_SPAN CURR with VFOB on Sub and"
                            " 07 D2 %s returned %d after %d frames, expected %d after"
                            " %s\n", lookups[i].name, lookup_set_ret[i],
                    (int)(lookup_read_mark[i] - lookup_set_mark[i]),
                    lookups[i].error, sequence);
            failed = 1;
        }

        if (lookup_read_ret[i] != lookups[i].error
                || lookup_end_mark[i] != lookup_read_mark[i] + expected_frames
                || !frame_is(&test, lookup_read_mark[i], read_band, sizeof(read_band))
                || (expected_frames == 2
                    && !frame_is(&test, lookup_read_mark[i] + 1,
                                 read_frequency, sizeof(read_frequency))))
        {
            fprintf(stderr, "get_level SPECTRUM_SPAN CURR with VFOB on Sub and"
                            " 07 D2 %s returned %d after %d frames, expected %d after"
                            " %s\n", lookups[i].name, lookup_read_ret[i],
                    (int)(lookup_end_mark[i] - lookup_read_mark[i]),
                    lookups[i].error, sequence);
            failed = 1;
        }
    }

    for (i = 0; i < 4; i++)
    {
        span_set[2] = cases[i].scope;
        span_read[2] = cases[i].scope;

        if (!frame_is(&test, set_mark[i], span_set, sizeof(span_set)))
        {
            fprintf(stderr, "set_level SPECTRUM_SPAN CURR with %s selected did"
                    " not send 27 15 %02X\n", cases[i].name, cases[i].scope);
            failed = 1;
        }

        if (!frame_is(&test, read_mark[i], span_read, sizeof(span_read)))
        {
            fprintf(stderr, "get_level SPECTRUM_SPAN CURR with %s selected did"
                    " not send 27 15 %02X\n", cases[i].name, cases[i].scope);
            failed = 1;
        }
    }

    rig_cleanup(rig);
#ifdef _WIN32
    WSACleanup();
#endif
    return failed;
}
