/*
 *  Hamlib CI-V backend - low level communication routines
 *  Copyright (c) 2000-2010 by Stephane Fillod
 *
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

#include "hamlib/config.h"

#include <string.h>  /* String function definitions */

#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "iofunc.h"
#include "misc.h"
#include "icom.h"
#include "icom_defs.h"
#include "frame.h"
#include "network_session.h"

/*
 * Put the subcommand bytes on the wire as the rigs expect them.
 * The DSP rigs (pro models) use multi-byte subcommands for their extra
 * parameters and levels: 0x501 goes out as 05 01, 0x1a0501 as 1a 05 01.
 * Returns the number of bytes written to out[] (1 to 3).
 */
static int icom_encode_subcmd(int subcmd, unsigned char out[])
{
    int n = 0;

    if (subcmd & 0xff0000)
    {
        out[n++] = (subcmd >> 16) & 0xff;
        out[n++] = (subcmd >> 8) & 0xff;
    }
    else if (subcmd & 0xff00)
    {
        out[n++] = (subcmd >> 8) & 0xff;
    }

    out[n++] = subcmd & 0xff;

    return n;
}

/*
 * Build a CI-V frame.
 * The whole frame is placed in frame[],
 * "re_id" is the transceiver's CI-V address,
 * "cmd" is the Command number,
 * "subcmd" is the Sub command number, set to -1 if not present in frame,
 * if the frame has no data, then the "data" pointer must be NULL,
 *      and data_len==0.
 * "data_len" holds the Data area length pointed by the "data" pointer.
 * REM: if "data" is NULL, then "data_len" MUST be 0.
 *
 * NB: the frame array must be big enough to hold the frame.
 *      The smallest frame is 6 bytes, the biggest is at least 13 bytes.
 */
int make_cmd_frame(unsigned char frame[], unsigned char re_id,
                   unsigned char ctrl_id,
                   unsigned char cmd, int subcmd,
                   const unsigned char *data, int data_len)
{
    int i = 0;

#if 0
    frame[i++] = PAD;   /* give old rigs a chance to flush their rx buffers */
#endif
    frame[i++] = PR;    /* Preamble code */
    frame[i++] = PR;
    frame[i++] = re_id;
    frame[i++] = ctrl_id;
    frame[i++] = cmd;

    if (subcmd != -1)
    {
        i += icom_encode_subcmd(subcmd, frame + i);
    }

    if (data_len != 0)
    {
        memcpy(frame + i, data, data_len);
        i += data_len;
    }

    frame[i++] = FI;        /* EOM code */

    return (i);
}

/*
 * Does a received frame answer the command we sent?
 *
 * A reply to a get echoes the command byte and the subcommand bytes exactly
 * as make_cmd_frame() put them on the wire. For the DSP rigs' multi-byte
 * subcommands that is more than one byte -- 0x501 goes out as 05 01 -- so
 * comparing the subcommand number with buf[5] alone never matched those and
 * every such getter (IC-746, IC-756PROII S_MEM_*) read on until it timed out.
 * The subcommand bytes are compared only as far as the frame carries them.
 *
 * "subcmd" is -1 when the command has none; then only "cmd" is checked.
 *
 * Returns 1 when the frame matches, 0 when it is some other frame.
 */
int icom_frame_matches_cmd(unsigned char cmd, int subcmd,
                           const unsigned char *frame, int frame_len)
{
    unsigned char sub[3];
    int sub_len, i;

    if (frame_len < 5 || frame[4] != cmd)
    {
        return 0;
    }

    if (subcmd == -1)
    {
        return 1;
    }

    sub_len = icom_encode_subcmd(subcmd, sub);

    for (i = 0; i < sub_len && 5 + i < frame_len; i++)
    {
        if (frame[5 + i] != sub[i])
        {
            return 0;
        }
    }

    return 1;
}

int icom_frame_fix_preamble(int frame_len, unsigned char *frame,
                            size_t frame_size)
{
    if (frame_len < 2 || (size_t)frame_len > frame_size || frame[0] != PR)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: invalid CI-V preamble or length %d\n",
                  __func__, frame_len);
        return -RIG_EPROTO;
    }

    if (frame[1] != PR)
    {
        if ((size_t)frame_len == frame_size)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: no room for CI-V preamble\n", __func__);
            return -RIG_EPROTO;
        }

        memmove(frame + 1, frame, frame_len);
        frame_len++;
    }

    return frame_len;
}

static unsigned char icom_controller_id(const RIG *rig)
{
    const struct icom_priv_caps *caps = rig->caps->priv;
    return caps->serial_full_duplex ? 0x80 : CTRLID;
}

/* Preserve command echoes for USB echo detection and standalone collision
 * bytes for bus arbitration. Incoming frames need canonical address offsets
 * before either the transaction or the async reader classifies them. */
static int icom_normalize_incoming(RIG *rig, unsigned char *buf,
                                   size_t capacity, int length)
{
    if (length >= 2 && buf[0] == PR
            && (buf[1] == icom_controller_id(rig) || buf[1] == BCASTID))
    {
        return icom_frame_fix_preamble(length, buf, capacity);
    }

    return length;
}

/*
 * Transport seam for CI-V frames. When a network session is present (Icom LAN
 * models), frames are tunneled over it; otherwise the standard serial/network
 * port is used. For all serial models priv->netsession is NULL, so these are
 * identical to a direct write_block()/read_icom_frame() on the rig port.
 */
static int icom_send_frame(RIG *rig, const unsigned char *frame, int len)
{
    struct icom_priv_data *priv = (struct icom_priv_data *)STATE(rig)->priv;

    if (priv->netsession)
    {
        /* civ_send returns the byte count on success; the caller expects
         * RIG_OK like write_block(), so translate. */
        int ret = icom_network_civ_send(priv->netsession, frame, len);
        return ret > 0 ? RIG_OK : ret;
    }

    return write_block(RIGPORT(rig), frame, len);
}

static int icom_recv_frame(RIG *rig, unsigned char *buf, size_t buflen)
{
    struct icom_priv_data *priv = (struct icom_priv_data *)STATE(rig)->priv;
    int length;

    if (priv->netsession)
    {
        length = icom_network_civ_recv(priv->netsession, buf, buflen,
                                       RIGPORT(rig)->timeout);
    }
    else
    {
        length = read_icom_frame(RIGPORT(rig), buf, buflen);
    }

    return icom_normalize_incoming(rig, buf, buflen, length);
}

/* A lost reply may hide a completed operation. The panel can change
 * which register a relative command addresses before a retry. */
static int ic9700_no_replay(RIG *rig, int cmd, int subcmd,
                            const unsigned char *payload, int payload_len)
{
    if (!RIG_IS_IC9700) { return 0; }

    if (cmd == C_SET_VFO) { return subcmd == S_XCHNG; }

    if (cmd == C_CTL_SPLT) { return subcmd >= 0; }

    if (!payload_len) { return 0; }

    /* Stopping the keyer is idempotent. Starting it is not. */
    if (cmd == C_SND_CW) { return payload_len != 1 || payload[0] != 0xff; }

    if (cmd == C_SND_VOICE) { return payload[0] != 0; }

    return cmd == C_SEND_SEL_FREQ || cmd == C_SEND_SEL_MODE
           || cmd == C_SET_FREQ || cmd == C_SET_MODE
           || (cmd == C_CTL_FUNC && subcmd == S_FUNC_SATM)
           || (cmd == C_CTL_MEM && (subcmd == S_MEM_DATA_MODE
                                    || subcmd == S_MEM_FILT_WDTH));
}

/*
 * icom_one_transaction
 *
 * We assume that rig!=NULL, STATE(rig)!= NULL, payload!=NULL, data!=NULL, data_len!=NULL
 * Otherwise, you'll get a nice seg fault. You've been warned!
 * payload can be NULL if payload_len == 0
 * subcmd can be equal to -1 (no subcmd wanted)
 * if no answer is to be expected, data_len must be set to NULL to tell so
 *
 * return RIG_OK if transaction completed,
 * or a negative value otherwise indicating the error.
 */
static int icom_one_transaction(RIG *rig, unsigned char cmd, int subcmd,
                         const unsigned char *payload, int payload_len, unsigned char *data,
                         int *data_len)
{
    struct icom_priv_data *priv;
    const struct icom_priv_caps *priv_caps;
    struct rig_state *rs = STATE(rig);
    hamlib_port_t *rp = RIGPORT(rig);
    struct timeval start_time, current_time, elapsed_time;
    // this buf needs to be large enough for 0xfe strings for power up
    // at 115,200 this is now at least 150
    unsigned char buf[200];
    unsigned char sendbuf[MAXFRAMELEN];
    int frm_len, frm_data_len, retval;
    unsigned char ctrl_id;
    int collision_retry = 0;
    int no_replay = ic9700_no_replay(rig, cmd, subcmd, payload, payload_len);

    ENTERFUNC;
    memset(buf, 0, 200);
    memset(sendbuf, 0, MAXFRAMELEN);
    priv = (struct icom_priv_data *)rs->priv;
    priv_caps = (struct icom_priv_caps *)rig->caps->priv;

    ctrl_id = icom_controller_id(rig);

    // Should check return code and that write wrote cmd_len chars!

    set_transaction_active(rig);

collision_retry:

    // The IC7100 cannot separate the CI-V port from the USB CI-V
    // We see async packets coming in so we'll try and do the flush
    // This also means the IC7100 will not support async packets anymore
    if (rig->caps->rig_model == RIG_MODEL_IC7100)
    {
        rig_flush(rp);
    }

    frm_len = make_cmd_frame(sendbuf, priv->re_civ_addr, ctrl_id, cmd,
                             subcmd, payload, payload_len);


    if (data_len) { *data_len = 0; }

    retval = icom_send_frame(rig, sendbuf, frm_len);

    if (retval != RIG_OK)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(retval);
    }

    if (!priv_caps->serial_full_duplex && !priv->serial_USB_echo_off)
    {

        /*
         * read what we just sent, because TX and RX are looped,
         * and discard it...
         * - if what we read is not what we sent, then it means
         *          a collision on the CI-V bus occurred!
         *      - if we get a timeout, then retry to send the frame,
         *          up to rs->retry times.
         */

again1:
        retval = icom_recv_frame(rig, buf, sizeof(buf));

        if (retval == -RIG_ETIMEOUT || retval == 0)
        {
            /* Nothing received, CI-V interface is not echoing */
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_BUSERROR);
        }

        if (retval < 0)
        {
            set_transaction_inactive(rig);
            // Other error, return it
            RETURNFUNC(retval);
        }

        if (retval < 1)
        {
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_EPROTO);
        }

        /* A missing first preamble byte shifts every field in the echo. */
        if (retval == frm_len - 1 && memcmp(buf, sendbuf + 1, retval) == 0)
        {
            goto echo_received;
        }

        if (icom_is_async_frame(rig, retval, buf))
        {
            icom_process_async_frame(rig, retval, buf);
            goto again1;
        }

        // if we get a reply that is not our cmd/subcmd we should just ignore it and retry the read.
        // this should somewhat allow splitting the COM port between two controllers
        if (!icom_frame_matches_cmd(cmd, subcmd, buf, retval))
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: cmd x%02x subcmd x%x != buf x%02x x%02x so retry read\n",
                      __func__, cmd, subcmd, buf[4], buf[5]);
            goto again1;
        }

        // we might have 0xfe string during rig wakeup
        rig_debug(RIG_DEBUG_TRACE, "%s: DEBUG retval=%d, frm_len=%d, cmd=0x%02x\n",
                  __func__, retval, frm_len, cmd);

        if (retval != frm_len && cmd == C_SET_PWR)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: removing 0xfe power up echo, len=%d", __func__,
                      frm_len);

            while (buf[2] == 0xfe)
            {
                memmove(buf, &buf[1], frm_len--);
            }

            dump_hex(buf, frm_len);
        }

        switch (buf[retval - 1])
        {
        case COL:

            /* Collision */
            // IC746 for example responds 0xfc when tuning is active so we will retry
            if (collision_retry++ < 20 && !no_replay)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: collision retry#%d\n", __func__,
                          collision_retry);
                hl_usleep(500 *
                          1000); // 500ms 20 times for ~15 second max before we back out for a retry if needed
                goto collision_retry;
            }

            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_BUSBUSY);

        case FI:
            /* Ok, normal frame */
            break;

        default:
            /* Timeout after reading at least one character */
            /* Problem on ci-v bus? */
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_BUSERROR);
        }

        if (retval != frm_len)
        {
            /* Not the same length??? */
            /* Problem on ci-v bus? */
            /* Someone else got a packet in? */
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_EPROTO);
        }

        // first 2 bytes of everything are 0xfe so we won't test those
        // this allows some corruption of the 0xfe bytes which has been seen in the wild
        if (memcmp(&buf[2], &sendbuf[2], frm_len - 2) != 0)
        {
            /* Frames are different? */
            /* Problem on ci-v bus? */
            /* Someone else got a packet in? */
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_EPROTO);
        }
    }

echo_received:
    /*
     * expect an answer?
     */
    if (data_len == NULL)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(RIG_OK);
    }

    gettimeofday(&start_time, NULL);

read_another_frame:
    /*
     * wait for ACK ...
     * FIXME: handle padding/collisions
     * ACKFRMLEN is the smallest frame we can expect from the rig
     */
    priv->serial_USB_echo_off = 1;
again2:
    buf[0] = 0;
    frm_len = icom_recv_frame(rig, buf, sizeof(buf));

    if (frm_len <= 0)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(frm_len);
    }

    if (frm_len > 4 && memcmp(buf, sendbuf, frm_len) == 0)
    {
        priv->serial_USB_echo_off = 0;
        goto again2;
    }

    // https://github.com/Hamlib/Hamlib/issues/1575
    // these types of async can interrupt the cmd we sent
    // if our host number changes must not be for us
    if (icom_is_async_frame(rig, frm_len, buf))
    {
        icom_process_async_frame(rig, frm_len, buf);
        goto again2;
    }

    // IC-PW2 was sending fe fe 94 aa 1c 03
    if (buf[3] == 0xaa || buf[2] == 0xaa)
    {
        goto again2;
    }

    // The frame must be the response to the command we sent: a set replies
    // ACK/NAK/COL, a get echoes our cmd (and subcmd). A data frame carrying
    // some other cmd is an unsolicited or interleaved reply (e.g. on a shared
    // or echoing CI-V bus), so skip it and read the next frame. A frame no
    // longer than an ACK is not skipped: it is a garbled ACK and is rejected
    // below as a protocol error.
    if (frm_len > ACKFRMLEN
            && buf[4] != ACK && buf[4] != NAK && buf[4] != COL
            && !icom_frame_matches_cmd(cmd, subcmd, buf, frm_len))
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: cmd x%02x subcmd x%x != buf x%02x x%02x so retry read\n",
                  __func__, cmd, subcmd, buf[4], buf[5]);
        goto again2;
    }

    if (sendbuf[3] != buf[2])
    {
        if (no_replay)
        {
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_EPROTO);
        }

        rig_debug(RIG_DEBUG_VERBOSE, "%s: unknown async?  read again\n", __func__);
        hl_usleep(100);
        rig_flush(rp);
        collision_retry++;

        if (collision_retry < 2)
        {
            goto collision_retry;
        }
    }


#if 0

    // this was causing rigctld to fail on IC706 and WSJT-X
    // This dynamic detection is therefore disabled for now
    if (memcmp(buf, sendbuf, frm_len) == 0 && priv->serial_USB_echo_off)
    {
        // Hmmm -- got an echo back when not expected so let's change
        priv->serial_USB_echo_off = 0;
        // And try again
        frm_len = read_icom_frame(rp, buf, sizeof(buf));
    }

#endif

    if (frm_len < 0)
    {
        set_transaction_inactive(rig);

        if (priv_caps->re_civ_addr != priv->re_civ_addr)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: Icom timeout civ expected=%02x, used=%02x\n",
                      __func__, priv_caps->re_civ_addr, priv->re_civ_addr);
        }

        // RIG_TIMEOUT: timeout getting response, return timeout
        // other error: return it
        RETURNFUNC(frm_len);
    }

    if (frm_len < 1)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_EPROTO);
    }

    retval = icom_frame_fix_preamble(frm_len, buf, sizeof(buf));

    if (retval < 0)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(retval);
    }

    frm_len = retval;

    if (frm_len < 1)
    {
        rig_debug(RIG_DEBUG_ERR, "Unexpected frame len=%d\n", frm_len);
        RETURNFUNC(-RIG_EPROTO);
    }

    switch (buf[frm_len - 1])
    {
    case COL:
        set_transaction_inactive(rig);
        /* Collision */
        RETURNFUNC(-RIG_BUSBUSY);

    case FI:
        /* Ok, normal frame */
        break;

    case NAK:
        set_transaction_inactive(rig);

        /* An incomplete reply cannot prove a state change was refused. */
        if (no_replay)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        RETURNFUNC(-RIG_ERJCTED);

    default:
        set_transaction_inactive(rig);
        /* Timeout after reading at least one character */
        /* Problem on ci-v bus? */
        RETURNFUNC(-RIG_EPROTO);
    }

    if (frm_len < ACKFRMLEN)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_EPROTO);
    }

    if (no_replay && buf[3] != sendbuf[2])
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_EPROTO);
    }

    // if we send a bad command we will get back a NAK packet
    // e.g. fe fe e0 50 fa fd
    if (frm_len == 6 && NAK == buf[frm_len - 2])
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_ERJCTED);
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: frm_len=%d, frm_len-1=%02x, frm_len-2=%02x\n",
              __func__, frm_len, buf[frm_len - 1], buf[frm_len - 2]);

    // has to be one of these two now or frame is corrupt
    if (FI != buf[frm_len - 1] && ACK != buf[frm_len - 1])
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_BUSBUSY);
    }

    frm_data_len = frm_len - (ACKFRMLEN - 1);

    if (frm_data_len <= 0)
    {
        set_transaction_inactive(rig);
        RETURNFUNC(-RIG_EPROTO);
    }

    // TODO: Does ctrlid (detected by icom_is_async_frame) vary (seeing some code above using 0x80 for non-full-duplex)?
    if (icom_is_async_frame(rig, frm_len, buf))
    {
        int elapsedms;
        icom_process_async_frame(rig, frm_len, buf);

        gettimeofday(&current_time, NULL);
        timersub(&current_time, &start_time, &elapsed_time);

        elapsedms = (int)(elapsed_time.tv_sec * 1000 + elapsed_time.tv_usec / 1000);

        if (elapsedms > rp->timeout)
        {
            set_transaction_inactive(rig);
            RETURNFUNC(-RIG_ETIMEOUT);
        }

        goto read_another_frame;
    }

    set_transaction_inactive(rig);

    /* Only a complete NAK above permits a keyer retry. */
    if (no_replay && (cmd == C_SND_CW || cmd == C_SND_VOICE)
            && (frm_data_len != 1 || buf[4] != ACK))
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    *data_len = frm_data_len;

    if (data != NULL) { memcpy(data, buf + 4, *data_len); }

    /*
     * TODO: check addresses in reply frame
     */

    RETURNFUNC(RIG_OK);
}

/*
 * icom_transaction
 *
 * This function honors rigport.retry count.
 *
 * We assume that rig!=NULL, STATE(rig)!= NULL, payload!=NULL, data!=NULL, data_len!=NULL
 * Otherwise, you'll get a nice seg fault. You've been warned!
 * payload can be NULL if payload_len == 0
 * subcmd can be equal to -1 (no subcmd wanted)
 *
 * return RIG_OK if transaction completed,
 * or a negative value otherwise indicating the error.
 */
int icom_transaction(RIG *rig, int cmd, int subcmd,
                     const unsigned char *payload, int payload_len, unsigned char *data,
                     int *data_len)
{
    int retval, retry;

    ENTERFUNC;
    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: cmd=0x%02x, subcmd=0x%02x, payload_len=%d\n", __func__,
              cmd, subcmd, payload_len);

    retry = RIGPORT(rig)->retry;

    if (ic9700_no_replay(rig, cmd, subcmd, payload, payload_len)) { retry = 0; }

    do
    {
        retval = icom_one_transaction(rig, cmd, subcmd, payload, payload_len, data,
                                      data_len);

        // codes that make us return immediately
        if (retval == RIG_OK || retval == -RIG_ERJCTED || retval == -RIG_BUSERROR)
        {
            break;
        }

        rig_debug(RIG_DEBUG_WARN, "%s: retry=%d: %s\n", __func__, retry,
                  rigerror(retval));

        // On some serial errors we may need a bit of time
        hl_usleep(100 * 1000); // pause just a bit
    }
    while (retry-- > 0);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: failed: %s\n", __func__, rigerror(retval));
    }

    RETURNFUNC(retval);
}

/* used in read_icom_frame as end of block */
static const char icom_block_end[2] = { FI, COL};
#define icom_block_end_length 2

/*
 * Read a whole CI-V frame (until 0xfd is encountered).
 *
 * TODO: strips padding/collisions
 * FIXME: check return codes/bytes read
 */
static int read_icom_frame_generic(hamlib_port_t *p,
                                   const unsigned char rxbuffer[],
                                   size_t rxbuffer_len, int direct)
{
    int read = 0;
    int retries = 10;
    unsigned char *rx_ptr = (unsigned char *) rxbuffer;

    // zeroize the buffer so we can still check contents after timeouts
    memset(rx_ptr, 0, rxbuffer_len);

    /*
     * OK, now sometimes we may time out, e.g. the IC7000 can time out
     * during a PTT operation. So, we will ensure that the last thing we
     * read was a proper end marker - if not, we will try again.
     *
     * read_string() keeps the last byte of what it is given for a NUL, so
     * reading stops when only that byte is left.
     */
    while (rxbuffer_len - (size_t) read > 1)
    {
        int i;

        if (direct)
        {
            i = read_string_direct(p, rx_ptr, rxbuffer_len - read,
                                   icom_block_end, icom_block_end_length, 0, 1);
        }
        else
        {
            i = read_string(p, rx_ptr, rxbuffer_len - read,
                            icom_block_end, icom_block_end_length, 0, 1);
        }

        if (i < 0 && i != -RIG_BUSBUSY) /* die on errors */
        {
            return (i);
        }

        if (i == 0) /* nothing read?*/
        {
            if (--retries <= 0) /* Tried enough times? */
            {
                return (read);
            }
        }

        /* OK, we got something. add it in and continue */
        if (i > 0)
        {
            read   += i;
            rx_ptr += i;

            if (rxbuffer[read - 1] == FI || rxbuffer[read - 1] == COL)
            {
                break;
            }
        }
    }

    if (read == 0) /* a buffer of 0 or 1 byte holds no frame */
    {
        return (read);
    }

    // Check that we have a valid frame preamble (which might be just a single preamble character)
    // Or an error code
    if (rxbuffer[0] != PR && rxbuffer[0] != COL)
    {
        return -RIG_EPROTO;
    }

    return (read);
}

int read_icom_frame(hamlib_port_t *p, const unsigned char rxbuffer[],
                    size_t rxbuffer_len)
{
    return read_icom_frame_generic(p, rxbuffer, rxbuffer_len, 0);
}

int read_icom_frame_direct(hamlib_port_t *p, const unsigned char rxbuffer[],
                           size_t rxbuffer_len)
{
    return read_icom_frame_generic(p, rxbuffer, rxbuffer_len, 1);
}

int icom_read_frame_direct(RIG *rig, size_t buffer_length,
                           const unsigned char *buffer)
{
    int length = read_icom_frame_direct(RIGPORT(rig), buffer, buffer_length);
    return icom_normalize_incoming(rig, (unsigned char *)buffer, buffer_length,
                                   length);
}

/*
 * convert mode and width as expressed by Hamlib frontend
 * to mode and passband data understandable by a CI-V rig
 *
 * if pd == -1, no passband data is to be sent
 *
 * return RIG_OK if everything's fine, negative value otherwise
 *
 * TODO: be more exhaustive
 * assumes rig!=NULL
 */
int rig2icom_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width,
                  unsigned char *md, signed char *pd)
{
    unsigned char icmode;
    signed char icmode_ext;
    pbwidth_t width_tmp = width;
    const struct icom_priv_data *priv_data = (struct icom_priv_data *)
            STATE(rig)->priv;

    ENTERFUNC;
    rig_debug(RIG_DEBUG_TRACE, "%s: mode=%d, width=%d\n", __func__, (int)mode,
              (int)width);
    icmode_ext = -1;

    if (width == RIG_PASSBAND_NOCHANGE) // then we read width so we can reuse it
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: width==RIG_PASSBAND_NOCHANGE\n", __func__);
        rmode_t tmode;
        int ret = rig_get_mode(rig, vfo, &tmode, &width);

        if (ret != RIG_OK)
        {
            rig_debug(RIG_DEBUG_WARN,
                      "%s: Failed to get width for passband nochange err=%s\n", __func__,
                      rigerror(ret));
        }
    }

    switch (mode)
    {
    case RIG_MODE_AM:   icmode = S_AM; break;

    case RIG_MODE_PKTAM:   icmode = S_AM; break;

    case RIG_MODE_AMN:  icmode = S_AMN; break;

    case RIG_MODE_AMS:  icmode = S_AMS; break;

    case RIG_MODE_CW:   icmode = S_CW; break;

    case RIG_MODE_CWR:  icmode = S_CWR; break;

    case RIG_MODE_USB:  icmode = S_USB; break;

    case RIG_MODE_PKTUSB:
        icmode = S_USB;

        if (rig->caps->rig_model == RIG_MODEL_IC7800)
        {
            icmode = S_PSK;
        }

        break;

    case RIG_MODE_LSB:  icmode = S_LSB; break;

    case RIG_MODE_PKTLSB:
        icmode = S_LSB;

        if (rig->caps->rig_model == RIG_MODEL_IC7800)
        {
            icmode = S_PSKR;
        }

        break;

    case RIG_MODE_RTTY: icmode = S_RTTY; break;

    case RIG_MODE_RTTYR:    icmode = S_RTTYR; break;

    case RIG_MODE_PSK:  icmode = S_PSK; break;

    case RIG_MODE_PSKR: icmode = S_PSKR; break;

    case RIG_MODE_FM:   icmode = S_FM; break;

    case RIG_MODE_PKTFM: icmode = S_FM; break;

    case RIG_MODE_FMN:  icmode = S_FMN; break;

    case RIG_MODE_PKTFMN:  icmode = S_FMN; break;

    case RIG_MODE_WFM:  icmode = S_WFM; break;

    case RIG_MODE_P25:  icmode = S_P25; break;

    case RIG_MODE_DSTAR:    icmode = S_DSTAR; break;

    case RIG_MODE_DPMR: icmode = S_DPMR; break;

    case RIG_MODE_NXDNVN:   icmode = S_NXDNVN; break;

    case RIG_MODE_NXDN_N:   icmode = S_NXDN_N; break;

    case RIG_MODE_DCR:  icmode = S_DCR; break;

    case RIG_MODE_DD:   icmode = S_DD; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: Unsupported Hamlib mode %s\n", __func__,
                  rig_strrmode(mode));
        RETURNFUNC(-RIG_EINVAL);
    }

    if (width_tmp != RIG_PASSBAND_NOCHANGE)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: width_tmp=%ld\n", __func__, width_tmp);
        pbwidth_t medium_width = rig_passband_normal(rig, mode);

        if (width == RIG_PASSBAND_NORMAL)
        {
            // Use rig default for "normal" passband
            icmode_ext = -1;
        }
        else if (width < medium_width)
        {
            icmode_ext = PD_NARROW_3;
        }
        else if (width == medium_width)
        {
            icmode_ext = PD_MEDIUM_3;
        }
        else
        {
            icmode_ext = PD_WIDE_3;
        }

        if (rig->caps->rig_model == RIG_MODEL_ICR7000)
        {
            if (mode == RIG_MODE_USB || mode == RIG_MODE_LSB)
            {
                icmode = S_R7000_SSB;
                icmode_ext = 0x00;
            }
            else if (mode == RIG_MODE_AM && icmode_ext == -1)
            {
                icmode_ext = PD_WIDE_3; /* default to Wide */
            }
        }

        *pd = icmode_ext;
    }
    else
    {
        // filter should already be set elsewhere
        *pd = priv_data->filter;
    }

    *md = icmode;
    RETURNFUNC(RIG_OK);
}

/*
 * assumes rig!=NULL, mode!=NULL, width!=NULL
 */
void icom2rig_mode(RIG *rig, unsigned char md, int pd, rmode_t *mode,
                   pbwidth_t *width)
{
    rig_debug(RIG_DEBUG_TRACE, "%s: mode=0x%02x, pd=%d\n", __func__, md, pd);

    // Some rigs return fixed with for FM mode
    if (RIG_IS_IC7300 || RIG_IS_IC7300MK2 || RIG_IS_IC9700 || RIG_IS_IC705) {
        if (md == S_FM) {
            *mode = RIG_MODE_FM;

            if (*width == 1) { *width = 15000; }
            else if (*width == 2) { *width = 10000; }
            else { *width = 7000; }

            return;
        } else if (md == S_WFM) {
           
            // For IC-705, *width will always be 1
            // At least this works for IC-705

            *mode = RIG_MODE_WFM;
            *width = 200000;

            return;
        }
        // If not FM nor SFM mode,
        // fall down this block for further processing
    }

    *width = RIG_PASSBAND_NORMAL;

    switch (md)
    {
    case S_AM:  if (rig->caps->rig_model == RIG_MODEL_ICR30 && pd == 0x02)
        {
            *mode = RIG_MODE_AMN;
        }
        else
        {
            *mode = RIG_MODE_AM;
        }  break;

    case S_AMS: *mode = RIG_MODE_AMS; break;

    case S_CW:  *mode = RIG_MODE_CW; break;

    case S_CWR: *mode = RIG_MODE_CWR; break;

    case S_FM:  if (rig->caps->rig_model == RIG_MODEL_ICR7000
                        && pd == 0x00)
        {
            *mode = RIG_MODE_USB;
            *width = rig_passband_normal(rig, RIG_MODE_USB);
            return;
        }
        else if (rig->caps->rig_model == RIG_MODEL_ICR30 && pd == 0x02)
        {
            *mode = RIG_MODE_FMN;
        }
        else
        {
            *mode = RIG_MODE_FM;
        } break;

    case S_WFM:     *mode = RIG_MODE_WFM; break;

    case S_USB:     *mode = RIG_MODE_USB; break;

    case S_LSB:     *mode = RIG_MODE_LSB; break;

    case S_RTTY:    *mode = RIG_MODE_RTTY; break;

    case S_RTTYR:   *mode = RIG_MODE_RTTYR; break;

    case S_PSK:
        *mode = RIG_MODE_PSK;

        if (rig->caps->rig_model == RIG_MODEL_IC7800)
        {
            *mode = RIG_MODE_PKTUSB;
        }

        break;

    case S_PSKR:
        *mode = RIG_MODE_PSKR;

        if (rig->caps->rig_model == RIG_MODEL_IC7800)
        {
            *mode = RIG_MODE_PKTLSB;
        }

        break;

    case S_DSTAR:   *mode = RIG_MODE_DSTAR; break;

    case S_DD:      *mode = RIG_MODE_DD; break;

    case S_P25:     *mode = RIG_MODE_P25; break;

    case S_DPMR:    *mode = RIG_MODE_DPMR; break;

    case S_NXDNVN:  *mode = RIG_MODE_NXDNVN; break;

    case S_NXDN_N:  *mode = RIG_MODE_NXDN_N; break;

    case S_DCR: *mode = RIG_MODE_DCR; break;

    case 0xff:  *mode = RIG_MODE_NONE; break;   /* blank mem channel */

    default:
        rig_debug(RIG_DEBUG_ERR, "icom: Unsupported Icom mode %#.2x\n",
                  md);
        *mode = RIG_MODE_NONE;
    }

    /* Most rigs return 1-wide, 2-narrow; or if it has 3 filters: 1-wide, 2-middle,
           3-narrow. (Except for the 706 mkIIg 0-wide, 1-middle, 2-narrow.)  For DSP
           rigs these are presets, which can be programmed for 30 - 41 bandwidths,
           depending on mode  */

    if (pd >= 0 && (rig->caps->rig_model == RIG_MODEL_IC706MKIIG ||
                    rig->caps->rig_model == RIG_MODEL_IC706 ||
                    rig->caps->rig_model ==  RIG_MODEL_IC706MKII)) { pd++; }

    switch (pd)
    {
    case 0x01:

        /* if no wide filter defined it's the default */
        if (!(*width = rig_passband_wide(rig, *mode)))
        {
            *width = rig_passband_normal(rig, *mode);
        }

        break;

    case 0x02:
        if ((*width = rig_passband_wide(rig, *mode)))
        {
            *width = rig_passband_normal(rig, *mode);
        }
        else
            /* This really just depends on how you program the table. */
        {
            *width = rig_passband_narrow(rig, *mode);
        }

        break;

    case 0x03:
        *width = rig_passband_narrow(rig, *mode);
        break;

    case -1:
        break;        /* no passband data */

    default:
        rig_debug(RIG_DEBUG_ERR, "icom: Unsupported Icom mode width %#.2x\n", pd);
    }
}

