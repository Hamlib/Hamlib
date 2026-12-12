/*
 *  Hamlib JRC backend - Raytheon RAY-152 (a.k.a. JRC JSB-176) description
 *  Copyright (c) 2026 by unreal4me
 *
 *  The RAY-152 is a 150 W MF/HF marine SSB radiotelephone built by JRC for
 *  Raytheon Marine.  Remote control needs the optional RS-232C interface.
 *
 *  Credit: the command set below was learned from the flrig RAY152 driver,
 *  src/rigs/other/RAY152.cxx, Copyright (C) 2014 David Freese, W1HKJ
 *  (https://github.com/w1hkj/flrig).  No flrig code is used here.
 *
 *  Protocol notes:
 *   - 1200 baud, 8N1, DTR and RTS asserted (a real later-firmware unit does
 *     not answer at all with RTS low).
 *   - flrig expects the radio to echo every character it receives; a real
 *     later-firmware unit does not echo.  Whether it echoes is detected on
 *     open, so a non-echoing radio does not wait out a timeout per command.
 *   - Commands are ASCII terminated by CR.  Set commands produce no reply
 *     other than the echo (if any).
 *   - "E1"/"E0" enable/disable remote control.
 *   - "FTnnnnnn" / "FRnnnnnn" set TX / RX frequency in 100 Hz units.
 *   - "Mn" sets mode: 1=USB 2=LSB 3=H3E(AM) 4=A1A(CW) 5=F1B(FSK).
 *   - "X1"/"X0" transmit / receive.
 *   - "D+nn"/"D-nn" clarifier in 10 Hz units.
 *   - Volume "V": original firmware (as used by flrig) is "Vnnn", 0-255;
 *     later firmware reports and accepts "Vnn", 0-27.  The width seen in
 *     the status block selects the format and scale.
 *   - "Rnnn" RF gain and "Qnnn" squelch, 0-100.
 *   - "U" returns "Unnn", the meter reading (uncalibrated, not used here).
 *   - "O" returns a status block, one CR terminated field per line:
 *        A*  AGC            C*** memory channel  D+** clarifier
 *        FT****** TX freq   FR****** RX freq     I**** ITU channel
 *                                                (may be space padded, "I 401")
 *        M*  mode           N*   noise blanker   P*   power reduction
 *        Q*** squelch       R*** RF gain         V*** or V** volume
 *        Z*  meter function
 *
 *  The radio has no per-item read commands, so every read is served from
 *  the "O" status block.  At 1200 baud that block takes ~0.6 s, so it is
 *  cached briefly to let one poll cycle (freq + mode + ...) share a read.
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

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

#include "hamlib/config.h"

#ifdef HAVE_TERMIOS_H
#include <termios.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "hamlib/port.h"
#include "idx_builtin.h"
#include "iofunc.h"
#include "misc.h"
#include "cache.h"
#include "jrc.h"

#if defined(WIN32) && !defined(HAVE_TERMIOS_H)
#include "win32termios.h"   /* tcdrain() replacement */
#define RAY152_HAVE_TCDRAIN 1
#elif defined(HAVE_TERMIOS_H)
#define RAY152_HAVE_TCDRAIN 1
#endif

#define RAY152_MODES (RIG_MODE_USB|RIG_MODE_LSB|RIG_MODE_AM|RIG_MODE_CW|RIG_MODE_RTTY)
#define RAY152_TX_MODES (RIG_MODE_USB|RIG_MODE_LSB|RIG_MODE_AM|RIG_MODE_CW|RIG_MODE_RTTY)

#define RAY152_VFO (RIG_VFO_A|RIG_VFO_B)

#define RAY152_LEVEL_GET (RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_SQL)
#define RAY152_LEVEL_SET (RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_SQL)

#define RAY152_BUFSZ 64
#define RAY152_STATUS_MAX_LINES 16  /* 13 fields + echo + slack */
#define RAY152_CACHE_MS 300.0
#define RAY152_MAX_RIT 990          /* two digits of 10 Hz */
#define RAY152_FREQ_MIN 100000.0    /* 100.0 kHz */
#define RAY152_FREQ_MAX 29999900.0  /* 29,999.9 kHz */
/*
 * The radio needs time to apply a frequency command.  Measured on a
 * later-firmware unit: while it applies FT it still holds one more command
 * (so FT then FR back to back is fine), but a third command arriving in that
 * window, such as the M that often follows a tune, replaces the held FR and
 * the RX frequency never changes.  Applying took 60-70 ms for a small step
 * and 70-80 ms for a 29,999.9 <-> 100.0 kHz jump, counted from when the
 * command's CR left the wire.  An owner reported a unit ignoring input for
 * tens of milliseconds after either command.  Wait about twice that.
 */
#define RAY152_FREQ_SETTLE_MS 160

/* status block fields the getters depend on */
#define RAY152_GOT_FT  (1 << 0)
#define RAY152_GOT_FR  (1 << 1)
#define RAY152_GOT_M   (1 << 2)
#define RAY152_GOT_D   (1 << 3)
#define RAY152_GOT_V   (1 << 4)
#define RAY152_GOT_R   (1 << 5)
#define RAY152_GOT_Q   (1 << 6)
#define RAY152_GOT_Z   (1 << 7)
#define RAY152_GOT_ALL 0xff

struct ray152_priv_data
{
    freq_t rx_freq;
    freq_t tx_freq;
    rmode_t mode;
    shortfreq_t rit;
    int af;                     /* raw volume, 0..af_max */
    int af_max;                 /* 255 ("Vnnn") or 27 ("Vnn") */
    int af_digits;              /* 3 or 2, matches the radio's format */
    int rf;                     /* RF gain 0..100 */
    int sql;                    /* squelch 0..100 */
    split_t split;
    ptt_t ptt;
    int echo;                   /* radio echoes commands; decided on open */
    int echo_seen;              /* last ray152_send() got its echo */
    int status_valid;
    struct timespec status_time;
};

/* Mode digit 1..5 <-> hamlib mode */
static const rmode_t ray152_mode_table[] =
{
    RIG_MODE_NONE,  /* 0 unused */
    RIG_MODE_USB,   /* 1 USB (J3E) */
    RIG_MODE_LSB,   /* 2 LSB */
    RIG_MODE_AM,    /* 3 H3E */
    RIG_MODE_CW,    /* 4 A1A */
    RIG_MODE_RTTY,  /* 5 F1B */
};

static void ray152_invalidate(RIG *rig)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    priv->status_valid = 0;
}

/*
 * Read one CR terminated line into buf (CR and leading CR/LF stripped).
 * Returns length (>= 0) or a negative hamlib error.
 */
static int ray152_read_line(RIG *rig, char *buf, size_t bufsz)
{
    int retval;
    char *p;
    size_t len;

    retval = read_string(RIGPORT(rig), (unsigned char *) buf, bufsz, "\r", 1, 0,
                         1);

    if (retval < 0)
    {
        return retval;
    }

    buf[retval] = '\0';

    /* strip trailing CR / LF */
    len = strlen(buf);

    while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == '\n'))
    {
        buf[--len] = '\0';
    }

    /* strip any leading LF / NUL noise */
    p = buf;

    while (*p == '\n' || *p == '\r' || *p == ' ')
    {
        p++;
    }

    if (p != buf)
    {
        memmove(buf, p, strlen(p) + 1);
    }

    return (int) strlen(buf);
}

/*
 * Send a set command (must include the trailing CR) and, if the radio
 * echoes, consume the echo.  A missing echo is only a warning.
 */
static int ray152_send(RIG *rig, const char *cmd)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    char echo[RAY152_BUFSZ];
    size_t cmdlen = strlen(cmd);
    int retval;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd='%.*s'\n", __func__, (int)(cmdlen - 1),
              cmd);

    rig_flush(RIGPORT(rig));

    retval = write_block(RIGPORT(rig), (const unsigned char *) cmd, cmdlen);

    if (retval != RIG_OK)
    {
        return retval;
    }

    ray152_invalidate(rig);
    priv->echo_seen = 0;

    if (!priv->echo)
    {
        return RIG_OK;
    }

    retval = ray152_read_line(rig, echo, sizeof(echo));

    if (retval < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: no echo for '%.*s' (%s)\n", __func__,
                  (int)(cmdlen - 1), cmd, rigerror(retval));
    }
    else if (strncmp(echo, cmd, cmdlen - 1) != 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: echo mismatch: sent '%.*s' got '%s'\n",
                  __func__, (int)(cmdlen - 1), cmd, echo);
    }
    else
    {
        priv->echo_seen = 1;
    }

    return RIG_OK;
}

static int ray152_parse_digits(const char *s, int ndigits, int *val)
{
    int i, v = 0;

    for (i = 0; i < ndigits; i++)
    {
        if (!isdigit((unsigned char) s[i]))
        {
            return -RIG_EPROTO;
        }

        v = v * 10 + (s[i] - '0');
    }

    *val = v;
    return RIG_OK;
}

/*
 * Parse an unsigned number of 1..3 digits, allowing leading spaces.
 * Returns the number of digits, or a negative error.
 */
static int ray152_parse_num(const char *s, int *val)
{
    int n = 0, v = 0;

    while (*s == ' ')
    {
        s++;
    }

    while (isdigit((unsigned char) *s) && n < 4)
    {
        v = v * 10 + (*s++ - '0');
        n++;
    }

    if (n == 0 || n > 3 || *s != '\0')
    {
        return -RIG_EPROTO;
    }

    *val = v;
    return n;
}

/*
 * Fetch and parse the "O" status block, using a short-lived cache.
 */
static int ray152_get_status(RIG *rig)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    struct ray152_priv_data st;
    char line[RAY152_BUFSZ];
    int retval, lines, v;
    int got = 0;

    if (priv->status_valid
            && elapsed_ms(&priv->status_time, HAMLIB_ELAPSED_GET) < RAY152_CACHE_MS)
    {
        return RIG_OK;
    }

    rig_flush(RIGPORT(rig));

    retval = write_block(RIGPORT(rig), (const unsigned char *) "O\r", 2);

    if (retval != RIG_OK)
    {
        return retval;
    }

    /* parse into a copy; priv only changes if the whole block arrived */
    st = *priv;

    for (lines = 0; lines < RAY152_STATUS_MAX_LINES; lines++)
    {
        retval = ray152_read_line(rig, line, sizeof(line));

        if (retval < 0)
        {
            break;
        }

        rig_debug(RIG_DEBUG_TRACE, "%s: line '%s'\n", __func__, line);

        switch (line[0])
        {
        case 'F':
            if ((line[1] == 'R' || line[1] == 'T')
                    && ray152_parse_digits(line + 2, 6, &v) == RIG_OK)
            {
                if (line[1] == 'R')
                {
                    st.rx_freq = (freq_t) v * 100;
                    got |= RAY152_GOT_FR;
                }
                else
                {
                    st.tx_freq = (freq_t) v * 100;
                    got |= RAY152_GOT_FT;
                }
            }

            break;

        case 'M':
            if (line[1] >= '1' && line[1] <= '5')
            {
                st.mode = ray152_mode_table[line[1] - '0'];
                got |= RAY152_GOT_M;
            }

            break;

        case 'D':
            if ((line[1] == '+' || line[1] == '-')
                    && ray152_parse_digits(line + 2, 2, &v) == RIG_OK)
            {
                st.rit = (line[1] == '-' ? -v : v) * 10;
                got |= RAY152_GOT_D;
            }

            break;

        case 'V':
        {
            int n = ray152_parse_num(line + 1, &v);

            if (n == 2)
            {
                st.af_digits = 2;
                st.af_max = 27;
            }
            else if (n == 3)
            {
                st.af_digits = 3;
                st.af_max = 255;
            }

            if (n == 2 || n == 3)
            {
                st.af = v > st.af_max ? st.af_max : v;
                got |= RAY152_GOT_V;
            }

            break;
        }

        case 'R':
            if (ray152_parse_num(line + 1, &v) > 0)
            {
                st.rf = v > 100 ? 100 : v;
                got |= RAY152_GOT_R;
            }

            break;

        case 'Q':
            if (ray152_parse_num(line + 1, &v) > 0)
            {
                st.sql = v > 100 ? 100 : v;
                got |= RAY152_GOT_Q;
            }

            break;

        case 'Z':
            got |= RAY152_GOT_Z;
            break;

        default:
            /* "O" echo, A, C, I, N, P: not used */
            break;
        }

        if (line[0] == 'Z')
        {
            break;      /* last field of the block */
        }
    }

    if (got != RAY152_GOT_ALL)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: incomplete status block (FT=%d FR=%d M=%d D=%d V=%d R=%d Q=%d Z=%d)\n",
                  __func__, !!(got & RAY152_GOT_FT), !!(got & RAY152_GOT_FR),
                  !!(got & RAY152_GOT_M), !!(got & RAY152_GOT_D), !!(got & RAY152_GOT_V),
                  !!(got & RAY152_GOT_R), !!(got & RAY152_GOT_Q), !!(got & RAY152_GOT_Z));
        priv->status_valid = 0;
        return retval < 0 ? retval : -RIG_EPROTO;
    }

    *priv = st;
    priv->status_valid = 1;
    elapsed_ms(&priv->status_time, HAMLIB_ELAPSED_SET);

    return RIG_OK;
}

/*
 * Wait until everything written so far has left the serial port.  Without
 * an echo to wait for, write_block() returns as soon as the bytes are queued.
 */
static void ray152_drain(RIG *rig)
{
#ifdef RAY152_HAVE_TCDRAIN
    const hamlib_port_t *rp = RIGPORT(rig);

    if (rp->type.rig == RIG_PORT_SERIAL && rp->fd >= 0 && tcdrain(rp->fd) != 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: tcdrain failed\n", __func__);
    }

#endif
}

static int ray152_send_freq(RIG *rig, char which, freq_t freq)
{
    char cmd[RAY152_BUFSZ];
    long f, settle_us;
    int retval;

    /* check before converting: freq may be NaN or huge */
    if (!isfinite(freq) || freq < RAY152_FREQ_MIN || freq > RAY152_FREQ_MAX)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: F%c %.0f Hz out of range\n", __func__, which,
                  freq);
        return -RIG_EINVAL;
    }

    f = (long)((freq + 50) / 100);   /* 100 Hz resolution */

    SNPRINTF(cmd, sizeof(cmd), "F%c%06ld\r", which, f);
    retval = ray152_send(rig, cmd);

    if (retval != RIG_OK)
    {
        return retval;
    }

    if (which == 'T')
    {
        /*
         * The core caches VFO B (TX) only for split TX writes; after a
         * simplex tune or split off its cached value would be stale.
         */
        rig_set_cache_freq(rig, RIG_VFO_B, 0);
    }

    /*
     * Let the radio apply the frequency before the next command (see
     * RAY152_FREQ_SETTLE_MS).  Wait for the command to leave the wire
     * first: tcdrain() returns as soon
     * as a USB adapter (or com0com) has the bytes, about 75 ms early for
     * a 9-byte command at 1200 baud.
     */
    ray152_drain(rig);
    settle_us = RAY152_FREQ_SETTLE_MS * 1000L;

    if (!((struct ray152_priv_data *) STATE(rig)->priv)->echo_seen
            && RIGPORT(rig)->type.rig == RIG_PORT_SERIAL
            && RIGPORT(rig)->parm.serial.rate > 0)
    {
        /* no echo to prove it arrived: 10 bits per byte for 8N1 */
        settle_us += (long) strlen(cmd) * 10L * 1000000L
                     / RIGPORT(rig)->parm.serial.rate;
    }

    hl_usleep(settle_us);

    return RIG_OK;
}

static int ray152_is_tx_vfo(vfo_t vfo)
{
    return vfo == RIG_VFO_B || vfo == RIG_VFO_TX || vfo == RIG_VFO_SUB;
}

static int ray152_init(RIG *rig)
{
    struct ray152_priv_data *priv;

    priv = calloc(1, sizeof(*priv));

    if (!priv)
    {
        return -RIG_ENOMEM;
    }

    priv->split = RIG_SPLIT_OFF;
    priv->ptt = RIG_PTT_OFF;
    priv->af_max = 255;         /* until the status block tells us */
    priv->af_digits = 3;
    priv->echo = 1;             /* until open finds out */
    STATE(rig)->priv = priv;

    /*
     * flrig asserts DTR for this rig, and a real unit stays silent unless RTS
     * is asserted too (PTT is only ever the X command).  The user may still
     * override either with dtr_state / rts_state.
     */
    RIGPORT(rig)->parm.serial.dtr_state = RIG_SIGNAL_ON;
    RIGPORT(rig)->parm.serial.rts_state = RIG_SIGNAL_ON;

    return RIG_OK;
}

static int ray152_cleanup(RIG *rig)
{
    if (STATE(rig)->priv)
    {
        free(STATE(rig)->priv);
        STATE(rig)->priv = NULL;
    }

    return RIG_OK;
}

/*
 * Hand the radio back to local control and make sure E0 (and anything
 * queued before it) has left the port before the caller closes it: Windows
 * drops unsent bytes on close.
 */
static int ray152_release(RIG *rig)
{
    const struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    retval = ray152_send(rig, "E0\r");
    ray152_drain(rig);

    if (!priv->echo)
    {
        /*
         * tcdrain() may return once a USB adapter has the bytes rather than
         * once they are on the wire; E0 takes 25 ms at 1200 baud.
         */
        hl_usleep(150 * 1000);
    }

    return retval;
}

static int ray152_open(RIG *rig)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    priv->echo = 1;                        /* listen for echoes while probing */

    retval = ray152_send(rig, "E1\r");     /* remote control on */

    if (retval != RIG_OK)
    {
        return retval;
    }

    /* Z1 goes out in remote mode, so its echo decides for the session */
    retval = ray152_send(rig, "Z1\r");     /* meter function, as flrig does */

    if (retval != RIG_OK)
    {
        ray152_release(rig);
        return retval;
    }

    priv->echo = priv->echo_seen;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: radio %s commands\n", __func__,
              priv->echo ? "echoes" : "does not echo");

    retval = ray152_get_status(rig);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no valid status from radio: %s\n", __func__,
                  rigerror(retval));
        /* rig_open() closes the port without calling close: leave remote */
        ray152_release(rig);
        return retval;
    }

    /* keep the radio's own duplex setting: different TX and RX is split */
    priv->split = priv->tx_freq != priv->rx_freq ? RIG_SPLIT_ON : RIG_SPLIT_OFF;

    return RIG_OK;
}

static int ray152_close(RIG *rig)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;

    if (priv->ptt != RIG_PTT_OFF)
    {
        ray152_send(rig, "X0\r");
        priv->ptt = RIG_PTT_OFF;
    }

    return ray152_release(rig);             /* back to local control */
}

static int ray152_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s freq=%.0f\n", __func__,
              rig_strvfo(vfo), freq);

    if (priv->split == RIG_SPLIT_ON && ray152_is_tx_vfo(vfo))
    {
        return ray152_send_freq(rig, 'T', freq);
    }

    if (priv->split != RIG_SPLIT_ON)
    {
        /* simplex: keep TX on the same frequency, TX first like flrig */
        retval = ray152_send_freq(rig, 'T', freq);

        if (retval != RIG_OK)
        {
            return retval;
        }
    }

    return ray152_send_freq(rig, 'R', freq);
}

static int ray152_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval = ray152_get_status(rig);

    if (retval != RIG_OK)
    {
        return retval;
    }

    *freq = ray152_is_tx_vfo(vfo) ? priv->tx_freq : priv->rx_freq;
    return RIG_OK;
}

static int ray152_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    char cmd[RAY152_BUFSZ];
    int i, retval;

    for (i = 1; i <= 5; i++)
    {
        if (ray152_mode_table[i] == mode)
        {
            break;
        }
    }

    if (i > 5)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported mode %s\n", __func__,
                  rig_strrmode(mode));
        return -RIG_EINVAL;
    }

    /* filters are fixed per mode; width is ignored */
    SNPRINTF(cmd, sizeof(cmd), "M%d\r", i);
    retval = ray152_send(rig, cmd);

    if (retval == RIG_OK)
    {
        /* one mode for RX and TX: the core caches each VFO on its own */
        rig_set_cache_mode(rig, RIG_VFO_A, mode, rig_passband_normal(rig, mode));
        rig_set_cache_mode(rig, RIG_VFO_B, mode, rig_passband_normal(rig, mode));
    }

    return retval;
}

static int ray152_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                           pbwidth_t *width)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval = ray152_get_status(rig);

    if (retval != RIG_OK)
    {
        return retval;
    }

    *mode = priv->mode;
    *width = rig_passband_normal(rig, priv->mode);
    return RIG_OK;
}

static int ray152_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    retval = ray152_send(rig, ptt == RIG_PTT_OFF ? "X0\r" : "X1\r");

    if (retval == RIG_OK)
    {
        priv->ptt = (ptt == RIG_PTT_OFF) ? RIG_PTT_OFF : RIG_PTT_ON;
    }

    return retval;
}

static int ray152_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;

    /* the radio has no PTT query; report what we last commanded */
    *ptt = priv->ptt;
    return RIG_OK;
}

static int ray152_set_split_vfo(RIG *rig, vfo_t vfo, split_t split,
                                vfo_t tx_vfo)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    if (split == RIG_SPLIT_OFF)
    {
        /* simplex: bring TX back onto the RX frequency if it is elsewhere */
        retval = ray152_get_status(rig);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (priv->tx_freq != priv->rx_freq)
        {
            retval = ray152_send_freq(rig, 'T', priv->rx_freq);

            if (retval != RIG_OK)
            {
                return retval;
            }
        }
    }

    priv->split = split;
    return RIG_OK;
}

static int ray152_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split,
                                vfo_t *tx_vfo)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;

    *split = priv->split;
    *tx_vfo = RIG_VFO_B;
    return RIG_OK;
}

static int ray152_set_split_freq(RIG *rig, vfo_t vfo, freq_t tx_freq)
{
    return ray152_send_freq(rig, 'T', tx_freq);
}

static int ray152_get_split_freq(RIG *rig, vfo_t vfo, freq_t *tx_freq)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval = ray152_get_status(rig);

    if (retval != RIG_OK)
    {
        return retval;
    }

    *tx_freq = priv->tx_freq;
    return RIG_OK;
}

static int ray152_set_split_mode(RIG *rig, vfo_t vfo, rmode_t tx_mode,
                                 pbwidth_t tx_width)
{
    /* single mode for RX and TX */
    return ray152_set_mode(rig, RIG_VFO_A, tx_mode, tx_width);
}

static int ray152_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                                 pbwidth_t *tx_width)
{
    return ray152_get_mode(rig, RIG_VFO_A, tx_mode, tx_width);
}

static int ray152_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    char cmd[RAY152_BUFSZ];
    int steps;

    if (rit > RAY152_MAX_RIT || rit < -RAY152_MAX_RIT)
    {
        return -RIG_EINVAL;
    }

    steps = abs((int) rit) / 10;
    SNPRINTF(cmd, sizeof(cmd), "D%c%02d\r", rit < 0 ? '-' : '+', steps);
    return ray152_send(rig, cmd);
}

static int ray152_get_rit(RIG *rig, vfo_t vfo, shortfreq_t *rit)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval = ray152_get_status(rig);

    if (retval != RIG_OK)
    {
        return retval;
    }

    *rit = priv->rit;
    return RIG_OK;
}

static int ray152_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    char cmd[RAY152_BUFSZ];
    int v;

    /* NaN passes both clamps below and its int conversion is undefined */
    if (isnan(val.f))
    {
        return -RIG_EINVAL;
    }

    if (val.f < 0.0f) { val.f = 0.0f; }

    if (val.f > 1.0f) { val.f = 1.0f; }

    switch (level)
    {
    case RIG_LEVEL_AF:
        v = (int)(val.f * priv->af_max + 0.5f);
        SNPRINTF(cmd, sizeof(cmd), "V%0*d\r", priv->af_digits, v);
        return ray152_send(rig, cmd);

    case RIG_LEVEL_RF:
        v = (int)(val.f * 100.0f + 0.5f);
        SNPRINTF(cmd, sizeof(cmd), "R%03d\r", v);
        return ray152_send(rig, cmd);

    case RIG_LEVEL_SQL:
        v = (int)(val.f * 100.0f + 0.5f);
        SNPRINTF(cmd, sizeof(cmd), "Q%03d\r", v);
        return ray152_send(rig, cmd);

    default:
        return -RIG_EINVAL;
    }
}

static int ray152_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    struct ray152_priv_data *priv = STATE(rig)->priv;
    int retval;

    switch (level)
    {
    case RIG_LEVEL_AF:
    case RIG_LEVEL_RF:
    case RIG_LEVEL_SQL:
        retval = ray152_get_status(rig);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (level == RIG_LEVEL_AF)
        {
            val->f = (float) priv->af / (float) priv->af_max;
        }
        else if (level == RIG_LEVEL_RF)
        {
            val->f = priv->rf / 100.0f;
        }
        else
        {
            val->f = priv->sql / 100.0f;
        }

        return RIG_OK;

    default:
        return -RIG_EINVAL;
    }
}

/*
 * Raytheon RAY-152 rig capabilities.
 */
struct rig_caps ray152_caps =
{
    RIG_MODEL(RIG_MODEL_RAY152),
    .model_name = "RAY-152",
    .mfg_name =  "Raytheon",
    .version =  "20261207.3",
    .copyright =  "LGPL",
    .status =  RIG_STATUS_ALPHA,
    .rig_type =  RIG_TYPE_TRANSCEIVER,
    .ptt_type =  RIG_PTT_RIG,
    .dcd_type =  RIG_DCD_NONE,
    .port_type =  RIG_PORT_SERIAL,
    .serial_rate_min =  1200,
    .serial_rate_max =  1200,
    .serial_data_bits =  8,
    .serial_stop_bits =  1,
    .serial_parity =  RIG_PARITY_NONE,
    .serial_handshake =  RIG_HANDSHAKE_NONE,
    .write_delay =  0,
    .post_write_delay =  0,
    .timeout =  500,
    .retry =  2,

    .has_get_func =  RIG_FUNC_NONE,
    .has_set_func =  RIG_FUNC_NONE,
    .has_get_level =  RAY152_LEVEL_GET,
    .has_set_level =  RAY152_LEVEL_SET,
    .has_get_parm =  RIG_PARM_NONE,
    .has_set_parm =  RIG_PARM_NONE,
    .level_gran = {
        /* AF step depends on firmware (1/255 or 1/27); any value is rounded */
        [LVL_AF] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 0 } },
        [LVL_RF] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 0.01f } },
        [LVL_SQL] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 0.01f } },
    },
    .parm_gran =  {},
    .ctcss_list =  NULL,
    .dcs_list =  NULL,
    .preamp =   { RIG_DBLST_END },
    .attenuator =   { RIG_DBLST_END },
    .max_rit =  Hz(RAY152_MAX_RIT),
    .max_xit =  Hz(0),
    .max_ifshift =  Hz(0),
    /* mode and PTT are shared by RX and TX, so any VFO may address them */
    .targetable_vfo =  RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE | RIG_TARGETABLE_PTT,
    .transceive =  RIG_TRN_OFF,
    .vfo_ops =  RIG_OP_NONE,
    .scan_ops =  RIG_SCAN_NONE,
    .bank_qty =   0,
    .chan_desc_sz =  0,

    .chan_list =  { RIG_CHAN_END },

    .rx_range_list1 =  {
        {kHz(100), Hz(RAY152_FREQ_MAX), RAY152_MODES, -1, -1, RAY152_VFO},
        RIG_FRNG_END,
    },
    .tx_range_list1 =  {
        /* 150 W PEP; LSB TX needs a CPU-board jumper cut on most units */
        {kHz(1600), Hz(RAY152_FREQ_MAX), RAY152_TX_MODES, W(5), W(150), RAY152_VFO},
        RIG_FRNG_END,
    },
    .rx_range_list2 =  {
        {kHz(100), Hz(RAY152_FREQ_MAX), RAY152_MODES, -1, -1, RAY152_VFO},
        RIG_FRNG_END,
    },
    .tx_range_list2 =  {
        {kHz(1600), Hz(RAY152_FREQ_MAX), RAY152_TX_MODES, W(5), W(150), RAY152_VFO},
        RIG_FRNG_END,
    },

    .tuning_steps =  {
        {RAY152_MODES, Hz(100)},
        RIG_TS_END,
    },
    /* fixed filters per mode; nominal values */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_CW | RIG_MODE_RTTY, Hz(500)},
        RIG_FLT_END,
    },

    .rig_init = ray152_init,
    .rig_cleanup = ray152_cleanup,
    .rig_open =  ray152_open,
    .rig_close =  ray152_close,
    .set_freq =  ray152_set_freq,
    .get_freq =  ray152_get_freq,
    .set_mode =  ray152_set_mode,
    .get_mode =  ray152_get_mode,
    .set_ptt = ray152_set_ptt,
    .get_ptt = ray152_get_ptt,
    .set_split_vfo = ray152_set_split_vfo,
    .get_split_vfo = ray152_get_split_vfo,
    .set_split_freq = ray152_set_split_freq,
    .get_split_freq = ray152_get_split_freq,
    .set_split_mode = ray152_set_split_mode,
    .get_split_mode = ray152_get_split_mode,
    .set_rit = ray152_set_rit,
    .get_rit = ray152_get_rit,
    .set_level = ray152_set_level,
    .get_level = ray152_get_level,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
