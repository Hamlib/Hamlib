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
 * selected, everything else is rejected.  As on the rig, only 07 D0 and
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
    unsigned char band[8] = { 0xfe, 0xfe, CTRLID, 0x00, C_SET_VFO, S_BAND_SEL,
                              0x00, 0xfd
                            };
    size_t length;

    nak[3] = test->rig_addr;
    ack[3] = test->rig_addr;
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

        if (length == 7 && frame[4] == C_SET_VFO)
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

static int expect_mode(RIG *rig, vfo_t vfo, rmode_t expected, pbwidth_t bw)
{
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    int status = rig_get_mode(rig, vfo, &mode, &width);

    if (status == RIG_OK && mode == expected && width == bw) { return 0; }

    fprintf(stderr, "%s mode %s/%ld (status %d), expected %s/%ld\n",
            rig_strvfo(vfo), rig_strrmode(mode), (long)width, status,
            rig_strrmode(expected), (long)bw);
    return 1;
}

static int check_mode_writes(RIG *rig, struct dual_peer *peer)
{
    static const struct
    {
        vfo_t rx, tx;
        rmode_t rx_mode, tx_mode;
        pbwidth_t width;
        int cache_ms;
    } cases[] =
    {
        {
            RIG_VFO_MAIN_A, RIG_VFO_MAIN_B, RIG_MODE_USB, RIG_MODE_RTTY,
            RIG_PASSBAND_NOCHANGE, 60000
        },
        {
            RIG_VFO_SUB_A, RIG_VFO_SUB_B, RIG_MODE_CW, RIG_MODE_RTTY,
            RIG_PASSBAND_NOCHANGE, 0
        },
        { RIG_VFO_MAIN_A, RIG_VFO_MAIN_B, RIG_MODE_USB, RIG_MODE_LSB, 0, 0 },
        { RIG_VFO_MAIN_A, RIG_VFO_MAIN_B, RIG_MODE_USB, RIG_MODE_RTTY, 2400, 0 }
    };
    rmode_t mode;
    pbwidth_t width;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, cases[i].cache_ms);

        if (rig_set_vfo(rig, cases[i].rx) != RIG_OK
                || rig_set_mode(rig, cases[i].tx, cases[i].tx_mode,
                                cases[i].width) != RIG_OK)
        {
            return 1;
        }

        /* A successful write populates the requested slot even if the
         * radio actually received 06 on the wrong VFO. */
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

        if (rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
                || mode != cases[i].rx_mode
                || rig_get_mode(rig, cases[i].tx, &mode, &width) != RIG_OK
                || mode != cases[i].tx_mode)
        {
            fprintf(stderr, "%s mode write with width %ld misdirected\n",
                    rig_strvfo(cases[i].tx), (long)cases[i].width);
            return 1;
        }
    }

    if (rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON,
                          RIG_VFO_MAIN_B) != RIG_OK
            || rig_set_split_mode(rig, RIG_VFO_MAIN_A, RIG_MODE_LSB,
                                  RIG_PASSBAND_NOCHANGE) != RIG_OK
            || peer->band || peer->letter[0]
            || expect_mode(rig, RIG_VFO_CURR, RIG_MODE_USB, 2400)
            || expect_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_LSB, 2400))
    {
        fprintf(stderr, "Split mode write did not preserve Main A\n");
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
            || expect_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_LSB, 2100)
            || rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG) != RIG_OK
            || expect_frequency(rig, RIG_VFO_CURR, 435200000)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 435200000)
            || expect_frequency(rig, RIG_VFO_CURR, 435200000)
            || expect_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_CWR, 400)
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
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000))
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
            || expect_frequency(rig, RIG_VFO_CURR, 145300000))
    {
        fprintf(stderr, "Rejected tuning left the bands exchanged\n");
        return 1;
    }

    peer->fault = DUAL_NORMAL;

    if (rig_vfo_op(rig, RIG_VFO_SUB_A, RIG_OP_XCHG) != RIG_OK
            || peer->band || !peer->letter[0]
            || expect_frequency(rig, RIG_VFO_CURR, 435200000))
    {
        fprintf(stderr, "Named exchange overwrote the incoming selection\n");
        return 1;
    }

    return 0;
}

static int check_keyed_split(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON,
                                 RIG_VFO_MAIN_B) != RIG_OK
            || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK
            || rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG) != -RIG_ENAVAIL
            || peer->exchanges
            || expect_frequency(rig, RIG_VFO_TX, 145200000)
            || rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 145200000
            || rig_set_split_freq(rig, RIG_VFO_CURR, freq) != RIG_OK
            || rig_set_split_freq(rig, RIG_VFO_CURR, 145300000) != -RIG_ENAVAIL)
    {
        fprintf(stderr, "Keyed split did not use the transmit frequency\n");
        return 1;
    }

    peer->fault = DUAL_SHORT_TX_FREQ;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != -RIG_EPROTO)
    {
        fprintf(stderr, "Truncated transmit frequency was accepted\n");
        return 1;
    }

    peer->fault = DUAL_REFUSE_TX_FREQ;

    if (rig_get_split_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK
            || peer->invalid_target
            || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK
            || expect_frequency(rig, RIG_VFO_CURR, 145100000)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000))
    {
        fprintf(stderr, "Unavailable TX read changed the keyed rig\n");
        return 1;
    }

    return 0;
}

static int check_first_selection(RIG *rig, struct dual_peer *peer)
{
    if (expect_frequency(rig, RIG_VFO_SUB_B, 435200000)
            || peer->band || !peer->letter[1]
            || rig_get_current_vfo_state(rig) != RIG_VFO_MAIN
            || expect_frequency(rig, RIG_VFO_A, 145100000)
            || rig_get_current_vfo_state(rig) != RIG_VFO_MAIN_A
            || expect_frequency(rig, RIG_VFO_B, 145200000)
            || peer->letter[0] || peer->band)
    {
        fprintf(stderr, "First A/B read remembered the wrong selection\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_B) != RIG_OK
            || expect_frequency(rig, RIG_VFO_A, 145100000)
            || !peer->letter[0] || peer->band)
    {
        fprintf(stderr, "Reading A lost the explicit B selection\n");
        return 1;
    }

    return 0;
}

static int check_voice(RIG *rig, struct dual_peer *peer)
{
    if (rig_send_voice_mem(rig, RIG_VFO_MAIN_B, 1) != RIG_OK
            || !peer->voice_on_b || !peer->letter[0] || peer->band)
    {
        fprintf(stderr, "Voice memory tried to restore an unknown VFO\n");
        return 1;
    }

    return 0;
}

static int check_legacy_targeting(RIG *rig, struct dual_peer *peer)
{
    if (rig_set_vfo(rig, RIG_VFO_B) != RIG_OK
            || expect_frequency(rig, RIG_VFO_SUB, 435100000)
            || peer->band || !peer->letter[0] || peer->band_queries)
    {
        fprintf(stderr, "Selecting B lost the known Main receiver\n");
        return 1;
    }

    /* The IC-910 implements the combined split setter. The frequency
     * takes effect even when the subsequent mode change is rejected. */
    if (rig->caps->rig_model == RIG_MODEL_IC910)
    {
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);

        if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
                || rig_set_split_vfo(rig, RIG_VFO_MAIN_A, RIG_SPLIT_ON,
                                     RIG_VFO_MAIN_B) != RIG_OK
                || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000))
        {
            fprintf(stderr, "Could not prepare IC-910 split\n");
            return 1;
        }

        peer->fault = DUAL_REFUSE_MODE;
        int status = rig_set_split_freq_mode(rig, RIG_VFO_CURR, 145300000,
                                             RIG_MODE_USB, RIG_PASSBAND_NOCHANGE);
        peer->fault = DUAL_NORMAL;

        if (status != -RIG_ERJCTED
                || expect_frequency(rig, RIG_VFO_MAIN_B, 145300000)
                || peer->band || peer->letter[0] || peer->band_queries)
        {
            fprintf(stderr, "Partial IC-910 split write left stale state\n");
            return 1;
        }
    }

    return 0;
}

static int check_satellite_panel(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    split_t split;
    vfo_t tx;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);

    if (rig_set_vfo(rig, RIG_VFO_MAIN) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN, 145200000)
            || expect_frequency(rig, RIG_VFO_SUB, 435300000))
    {
        return 1;
    }

    if (rig_set_split_vfo(rig, RIG_VFO_MAIN, RIG_SPLIT_ON, RIG_VFO_SUB) != RIG_OK
            || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) != RIG_OK
            || split != RIG_SPLIT_OFF || tx != RIG_VFO_SUB
            || rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 435300000 || peer->band)
    {
        fprintf(stderr, "Satellite duplex lost its Sub TX route\n");
        return 1;
    }

    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK
            || rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 435300000
            || rig_set_split_freq(rig, RIG_VFO_CURR, freq) != RIG_OK
            || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK
            || peer->invalid_target || peer->band)
    {
        fprintf(stderr, "Keyed satellite poll changed receiver\n");
        return 1;
    }

    peer->band = 1;

    if (expect_frequency(rig, RIG_VFO_CURR, 435300000)
            || expect_frequency(rig, RIG_VFO_OTHER, 145200000)
            || peer->band != 1)
    {
        fprintf(stderr, "Satellite selectors did not follow panel change\n");
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    char info[1024] = { 0 };
    int swaps = peer->band_selections;

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=Main Freq=0 Mode=None Width=0 RX=1 TX=0")
            || !strstr(info, "VFO=Sub Freq=435300000 Mode=USB")
            || peer->band_selections != swaps || peer->band != 1)
    {
        fprintf(stderr, "Satellite poll did not refresh only active Sub: %s\n",
                info);
        return 1;
    }

    peer->band = 0;
    return 0;
}

static int check_targeting(RIG *rig, struct dual_peer *peer)
{
    int band = peer->band;
    int main_b = peer->letter[0];
    int sub_b = peer->letter[1];
    freq_t freq;
    freq_t expected_b = band ? 435200000 : 145200000;
    int reads;
    int status;

    if (peer->legacy)
    {
        if (rig_get_freq(rig, RIG_VFO_SUB, &freq) != -RIG_ENAVAIL
                || (rig->caps->rig_model == RIG_MODEL_IC9100
                    && rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_DUAL_WATCH,
                                    &status) != -RIG_ENAVAIL)
                || peer->band || peer->letter_selections || peer->freq_reads
                || rig_set_vfo(rig, RIG_VFO_MAIN) != RIG_OK)
        {
            fprintf(stderr, "Unknown original receiver was not protected\n");
            return 1;
        }
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);

    if (expect_frequency(rig, RIG_VFO_SUB, sub_b ? 435200000 : 435100000)
            || peer->band != band || peer->letter_selections
            || (!peer->legacy && !peer->band_queries))
    {
        fprintf(stderr, "Sub read did not preserve the panel selection\n");
        return 1;
    }

    if (expect_frequency(rig, RIG_VFO_B, expected_b)
            || peer->band != band || !peer->letter[band])
    {
        fprintf(stderr, "VFOB did not address the selected receiver\n");
        return 1;
    }

    reads = peer->freq_reads;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (expect_frequency(rig, RIG_VFO_B, expected_b)
            || peer->freq_reads == reads || peer->band != band)
    {
        fprintf(stderr, "Expired VFOB did not read the same register\n");
        return 1;
    }

    if (peer->legacy) { return check_legacy_targeting(rig, peer); }

    if (rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_DUAL_WATCH, &status) != RIG_OK
            || peer->band != band)
    {
        fprintf(stderr, "Sub function read left the wrong receiver selected\n");
        return 1;
    }

    if (!band && (expect_frequency(rig, RIG_VFO_OTHER, 145100000)
                  || !peer->letter[0]))
    {
        fprintf(stderr, "Unselected Main VFO read changed the letter\n");
        return 1;
    }

    char info[1024] = { 0 };
    int selections = peer->letter_selections;

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=VFOA Freq=0 Mode=None Width=0")
            || !strstr(info, "VFO=VFOB Freq=0 Mode=None Width=0")
            || peer->letter_selections != selections || peer->band != band)
    {
        fprintf(stderr, "Polling selected or invented a VFO: %s\n", info);
        return 1;
    }

    if (rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B) != RIG_OK
            || rig_get_split_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != expected_b || peer->band != band || peer->letter[band]
            || rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF, RIG_VFO_A) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_B) != RIG_OK)
    {
        fprintf(stderr, "A/B split did not stay on receiver %d\n", band);
        return 1;
    }

    if (band)
    {
        return expect_frequency(rig, RIG_VFO_MAIN,
                                main_b ? 145200000 : 145100000)
               || peer->band != 1 || peer->letter[0] != main_b;
    }

    if (!sub_b)
    {
        peer->band = 1;

        if (expect_frequency(rig, RIG_VFO_A, 435100000)
                || peer->band != 1 || peer->letter[1])
        {
            fprintf(stderr, "Reading Sub A restored Main's letter on Sub\n");
            return 1;
        }

        peer->band = 0;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);

    if (expect_mode(rig, RIG_VFO_SUB, sub_b ? RIG_MODE_CWR : RIG_MODE_CW,
                    sub_b ? 400 : 500)
            || peer->band || expect_mode(rig, RIG_VFO_B, RIG_MODE_LSB, 2100))
    {
        return 1;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_set_freq(rig, RIG_VFO_SUB, 435300000) != RIG_OK
            || peer->band || expect_frequency(rig, RIG_VFO_SUB, 435300000)
            || expect_frequency(rig, RIG_VFO_B, 145200000)
            || rig_set_mode(rig, RIG_VFO_SUB, RIG_MODE_USB,
                            RIG_PASSBAND_NOCHANGE) != RIG_OK
            || peer->band || expect_mode(rig, RIG_VFO_SUB, RIG_MODE_USB,
                                         sub_b ? 400 : 500)
            || expect_mode(rig, RIG_VFO_B, RIG_MODE_LSB, 2100))
    {
        fprintf(stderr, "Sub write changed the wrong register or receiver\n");
        return 1;
    }

    if (rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 1) != RIG_OK
            || !rig_get_cache_satmode(rig)
            || expect_frequency(rig, RIG_VFO_B, 435300000)
            || peer->band
            || check_satellite_panel(rig, peer)
            || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, 0) != RIG_OK
            || rig_get_cache_satmode(rig)
            || expect_frequency(rig, RIG_VFO_B, 145200000))
    {
        fprintf(stderr, "VFOB did not follow satellite mode\n");
        return 1;
    }

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || peer->band || peer->letter[0]
            || rig_set_vfo(rig, RIG_VFO_SUB_A) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || peer->band != 1 || peer->letter[1])
    {
        fprintf(stderr, "MainB read did not restore known selection\n");
        return 1;
    }

    /* The panel can move while the last explicit SubA selection is cached. */
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);
    peer->band = 0;

    if (expect_frequency(rig, RIG_VFO_CURR, 145200000)
            || expect_frequency(rig, RIG_VFO_MAIN, 145200000) || peer->band)
    {
        fprintf(stderr, "Main read restored a stale receiver selection\n");
        return 1;
    }

    return 0;
}

static int check_cached_panel(RIG *rig, struct dual_peer *peer)
{
    char info[1024] = { 0 };
    freq_t freq;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);

    if (rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || expect_frequency(rig, RIG_VFO_MAIN_A, 145100000)
            || expect_mode(rig, RIG_VFO_MAIN_A, RIG_MODE_USB, 2400)
            || expect_frequency(rig, RIG_VFO_MAIN_B, 145200000)
            || rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=VFOA Freq=145100000 Mode=USB Width=2400")
            || !strstr(info, "VFO=VFOB Freq=145200000"))
    {
        fprintf(stderr, "Could not populate cached Main rows: %s\n", info);
        return 1;
    }

    int selections = peer->letter_selections;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=VFOA Freq=0 Mode=None Width=0")
            || !strstr(info, "VFO=VFOB Freq=0 Mode=None Width=0")
            || peer->letter_selections != selections)
    {
        fprintf(stderr, "Polling exposed expired Main rows: %s\n", info);
        return 1;
    }

    /* 25 01 cannot address Sub's unselected letter. A warm MainB
     * cache entry must not turn an unavailable request into success. */
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000);
    peer->band = 1;

    if (rig_get_freq(rig, RIG_VFO_OTHER, &freq) != -RIG_ENAVAIL
            || peer->band != 1 || peer->letter_selections != selections)
    {
        fprintf(stderr, "OTHER used a stale Main selection on Sub\n");
        return 1;
    }

    peer->band = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (rig_set_freq(rig, RIG_VFO_SUB_B, 435400000) != RIG_OK
            || expect_frequency(rig, RIG_VFO_SUB_B, 435400000)
            || rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || expect_mode(rig, RIG_VFO_MAIN_A, RIG_MODE_USB, 2400))
    {
        return 1;
    }

    selections = peer->letter_selections;
    int swaps = peer->band_selections;
    peer->letter[0] = 1;
    STATE(rig)->use_cached_freq = 1;
    STATE(rig)->use_cached_mode = 1;

    if (expect_frequency(rig, RIG_VFO_MAIN, 145200000)
            || expect_mode(rig, RIG_VFO_CURR, RIG_MODE_LSB, 2100))
    {
        return 1;
    }

    STATE(rig)->use_cached_freq = 0;
    STATE(rig)->use_cached_mode = 0;
    rmode_t mode;
    pbwidth_t width;
    __atomic_store_n(&STATE(rig)->morse_busy, true, __ATOMIC_RELEASE);
    int freq_rc = rig_get_freq(rig, RIG_VFO_CURR, &freq);
    int mode_rc = rig_get_mode(rig, RIG_VFO_CURR, &mode, &width);
    __atomic_store_n(&STATE(rig)->morse_busy, false, __ATOMIC_RELEASE);

    if (freq_rc != -RIG_ENAVAIL || mode_rc != -RIG_ENAVAIL)
    {
        fprintf(stderr, "Busy radio reported an unverified VFO\n");
        return 1;
    }

    peer->letter[1] = 1;
    peer->band = 1;

    if (expect_frequency(rig, RIG_VFO_CURR, 435400000)
            || rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=VFOB Freq=435400000")
            || peer->letter_selections != selections || peer->band_selections != swaps)
    {
        fprintf(stderr, "Panel change hidden by unlimited cache: %s\n", info);
        return 1;
    }

    peer->band = 0;
    return 0;
}

static int check_restore_errors(RIG *rig, struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;

    peer->fault = DUAL_BAD_BAND;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) != -RIG_EPROTO || peer->band)
    {
        fprintf(stderr, "Invalid 07 D2 response permitted a receiver swap\n");
        return 1;
    }

    peer->fault = DUAL_REFUSE_MODE;

    if (rig_get_mode(rig, RIG_VFO_SUB, &mode, &width) != -RIG_ERJCTED
            || peer->band)
    {
        fprintf(stderr, "Rejected mode read did not restore Main\n");
        return 1;
    }

    peer->fault = DUAL_REFUSE_MAIN;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) != -RIG_ERJCTED
            || peer->band != 1 || rig_get_current_vfo_state(rig) != RIG_VFO_CURR)
    {
        fprintf(stderr, "Rejected receiver restoration was not reported\n");
        return 1;
    }

    return 0;
}

static int check_panel(RIG *rig, struct dual_peer *peer)
{
    return check_targeting(rig, peer)
           || (!peer->legacy && !peer->band
               && (check_cached_panel(rig, peer) || check_restore_errors(rig, peer)));
}

static int check_dual_rig(rig_model_t model, int band, int main_b, int sub_b,
                          int (*check)(RIG *, struct dual_peer *))
{
    struct dual_peer peer =
    {
        .band = band,
        .letter = { main_b, sub_b },
        .legacy = model == RIG_MODEL_IC910 || model == RIG_MODEL_IC9100
    };
    pthread_t thread;
    int sockets[2];
    int failed;
    RIG *rig = rig_init(model);

    if (!rig) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_dual_peer, &peer) != 0)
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
    ((struct icom_priv_data *) STATE(rig)->priv)->serial_USB_echo_off = 1;
    STATE(rig)->comm_state = 1;

    failed = check(rig, &peer);

    stop_test_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    failed |= peer.invalid_target;

    if (failed)
    {
        fprintf(stderr, "%s starting on %s, Main %c, Sub %c failed\n",
                rig->caps->model_name, band ? "Sub" : "Main",
                main_b ? 'B' : 'A', sub_b ? 'B' : 'A');
    }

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
    rig_register(&ic9100_caps);
    rig_register(&ic910_caps);

    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 0, 0, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 1, 1, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 1, 0, 0, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 1, 1, 1, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9700NET, 0, 0, 0, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9100, 0, 0, 0, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC910, 0, 0, 0, check_panel);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 0, 0, check_mode_writes);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 0, 0, check_exchange);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 0, 0, check_keyed_split);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 1, 0, check_first_selection);
    failed |= check_dual_rig(RIG_MODEL_IC9700, 0, 0, 0, check_voice);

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
     * With split on, selecting VFO B through the public API sends 07 01
     * alone and records a bare RIG_VFO_B: VFO B of whichever band the rig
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
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;

    /*
     * rig_set_vfo() ends with a frequency read the peer refuses, so its
     * return value says nothing here; the selection frame and the VFO it
     * recorded do.
     */
    if (!frame_is(&test, vfo_b_mark, select_vfo_b, sizeof(select_vfo_b))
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
