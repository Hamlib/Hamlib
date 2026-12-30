/*
 *  Hamlib backend - SmartSDR TCP on port 4992
 *  See https://github.com/flexradio/smartsdr-api-docs/wiki/SmartSDR-TCPIP-API
 *  Copyright (c) 2024 by Michael Black W9MDB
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

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <poll.h>
#include <sys/socket.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "parallel.h"
#include "misc.h"
#include "bandplan.h"
#include "cache.h"
#include "flexradio.h"
#include "iofunc.h"
#include "rigctl_protocol.h"

static int smartsdr_set_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int smartsdr_get_freq(RIG *rig, vfo_t vfo, freq_t *freq);
//static int smartsdr_reset(RIG *rig, reset_t reset);
static int smartsdr_init(RIG *rig);
static int smartsdr_open(RIG *rig);
static int smartsdr_close(RIG *rig);
static int smartsdr_cleanup(RIG *rig);
static int smartsdr_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt);
static int smartsdr_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt);
static int smartsdr_set_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                             pbwidth_t width);
static int smartsdr_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                             pbwidth_t *width);
static int smartsdr_send_morse(RIG *rig, vfo_t vfo, const char *msg);
static int smartsdr_stop_morse(RIG *rig, vfo_t vfo);
//static int smartsdr_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);

struct smartsdr_edge
{
    int hz;
    bool known;
};

struct smartsdr_priv_data
{
    int slicenum; // slice 0-7 maps to A-H
    int seqnum;
    char line[8192];
    size_t used;
    unsigned int freq_updates;
    int ptt;
    int tx; // when 1 this slice has PTT control
    double freqA;
    rmode_t modeA;
    rmode_t modeB;
    struct smartsdr_edge filter_lo, filter_hi;
    int widthB;
};


#define DEFAULTPATH "127.0.0.1:4992"

#define SMARTSDR_FUNC  RIG_FUNC_MUTE
#define SMARTSDR_LEVEL RIG_LEVEL_PREAMP
#define SMARTSDR_PARM  RIG_PARM_NONE

#define SMARTSDR_MODES (RIG_MODE_USB|RIG_MODE_LSB|RIG_MODE_PKTUSB|RIG_MODE_PKTLSB|RIG_MODE_CW|RIG_MODE_AM|RIG_MODE_FM|RIG_MODE_FMN|RIG_MODE_SAM)

#define SMARTSDR_VFO (RIG_VFO_A)

#define SMARTSDR_ANTS 3

static int smartsdr_parse_S(RIG *rig, char *s, int count_for_tune);

int smartsdr_parse_status_value(const char *token, const char *prefix,
                                char *value, size_t value_size)
{
    size_t prefix_len = strlen(prefix);
    size_t value_len;

    if (strncmp(token, prefix, prefix_len) != 0)
    {
        return 0;
    }

    token += prefix_len;
    value_len = strlen(token);

    if (value_len == 0 || value_len >= value_size)
    {
        return -RIG_EPROTO;
    }

    memcpy(value, token, value_len + 1);
    return 1;
}

struct rig_caps smartsdr_a_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_A),
    .model_name =     "SmartSDR Slice A",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_b_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_B),
    .model_name =     "SmartSDR Slice B",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_c_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_C),
    .model_name =     "SmartSDR Slice C",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_d_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_D),
    .model_name =     "SmartSDR Slice D",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_e_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_E),
    .model_name =     "SmartSDR Slice E",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_f_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_F),
    .model_name =     "SmartSDR Slice F",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_g_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_G),
    .model_name =     "SmartSDR Slice G",
#include "smartsdr_caps.h"
};

struct rig_caps smartsdr_h_rig_caps =
{
    RIG_MODEL(RIG_MODEL_SMARTSDR_H),
    .model_name =     "SmartSDR Slice H",
#include "smartsdr_caps.h"
};


/* ************************************************************************* */

int smartsdr_init(RIG *rig)
{
    struct smartsdr_priv_data *priv;
    struct rig_state *rs = STATE(rig);
    hamlib_port_t *rp = RIGPORT(rig);

    ENTERFUNC;

    rs->priv = (struct smartsdr_priv_data *)calloc(1, sizeof(
                   struct smartsdr_priv_data));

    if (!rs->priv)
    {
        /* whoops! memory shortage! */
        RETURNFUNC(-RIG_ENOMEM);
    }

    priv = rs->priv;

    strncpy(rp->pathname, DEFAULTPATH, sizeof(rp->pathname));

    switch (rs->rig_model)
    {
    case RIG_MODEL_SMARTSDR_A: priv->slicenum = 0; break;

    case RIG_MODEL_SMARTSDR_B: priv->slicenum = 1; break;

    case RIG_MODEL_SMARTSDR_C: priv->slicenum = 2; break;

    case RIG_MODEL_SMARTSDR_D: priv->slicenum = 3; break;

    case RIG_MODEL_SMARTSDR_E: priv->slicenum = 4; break;

    case RIG_MODEL_SMARTSDR_F: priv->slicenum = 5; break;

    case RIG_MODEL_SMARTSDR_G: priv->slicenum = 6; break;

    case RIG_MODEL_SMARTSDR_H: priv->slicenum = 7; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unknown rig model=%s\n", __func__,
                  rs->model_name);
        RETURNFUNC(-RIG_ENIMPL);
    }

    priv->ptt = 0;

    RETURNFUNC(RIG_OK);
}

static int smartsdr_reply(const char *status)
{
    size_t digits = strspn(status, "0123456789abcdefABCDEF");

    if (digits == 0 || digits > 8 || (status[digits] && status[digits] != '|'))
    {
        return -RIG_EPROTO;
    }

    if (strtoul(status, NULL, 16) != 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: command rejected: %s\n", __func__, status);
        return -RIG_ERJCTED;
    }

    return RIG_OK;
}

static int smartsdr_recv(int fd, char *buf, int size, int timeout)
{
#ifdef _WIN32
    fd_set fds;
    struct timeval tv = { timeout / 1000, (timeout % 1000) * 1000 };
    FD_ZERO(&fds);
    FD_SET((SOCKET)fd, &fds);
    int ready = select(0, &fds, NULL, NULL, &tv);
#else
    struct pollfd pfd = { fd, POLLIN, 0 };
    int ready = poll(&pfd, 1, timeout);
#endif

    if (ready == 0) { return 0; }

    int n = ready < 0 ? -1 : (int)recv(fd, buf, size, 0);

    if (n < 0)
    {
#ifdef _WIN32
        int error = WSAGetLastError();

        if (error == WSAEINTR || error == WSAEWOULDBLOCK) { return 0; }

#else

        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        {
            return 0;
        }

#endif
    }

    return n > 0 ? n : -RIG_EIO;
}

/* A passive drain must leave a partial line for the next read. Only a
 * complete reply to the outstanding command can end a synchronous wait. */
static int smartsdr_receive(RIG *rig, int seq, int wait)
{
    struct smartsdr_priv_data *priv = STATE(rig)->priv;
    hamlib_port_t *port = RIGPORT(rig);
    int64_t deadline = rig_monotonic_ms() + port->timeout;
    char prefix[24];
    size_t len = snprintf(prefix, sizeof(prefix), "R%d|", seq);
    int result = -RIG_ETIMEOUT;
    int partial = priv->used != 0;

    if (port->fd < 0) { return -RIG_EIO; }

    for (;;)
    {
        char buf[4096];
        int64_t left = deadline - rig_monotonic_ms();
        int count = smartsdr_recv(port->fd, buf, sizeof(buf),
                                  wait && left > 0 ? (int)left : 0);

        if (count == 0 && !wait) { return RIG_OK; }

        if (count < 0) { return count; }

        for (int i = 0; i < count; ++i)
        {
            char c = buf[i];

            if (c != '\n' && c != '\r')
            {
                if (priv->used == 0 && c == '\0') { continue; }

                if (priv->used < sizeof(priv->line))
                {
                    priv->line[priv->used++] = c;
                }

                continue;
            }

            /* A buffered status still describes the slice on rejection,
             * but it started too early to correct the pending tune. */
            int count_for_tune = wait && !partial;
            partial = 0;
            size_t used = priv->used;
            priv->used = 0;

            if (used == 0) { continue; }

            if (used == sizeof(priv->line) || memchr(priv->line, '\0', used))
            {
                if (result == -RIG_ETIMEOUT && used >= len
                        && !memcmp(priv->line, prefix, len))
                {
                    result = -RIG_EPROTO;
                }

                continue;
            }

            priv->line[used] = '\0';
            rig_debug(RIG_DEBUG_TRACE, "%s: %s\n", __func__, priv->line);

            if (priv->line[0] == 'S')
            {
                smartsdr_parse_S(rig, priv->line, count_for_tune);
            }
            else if (result == -RIG_ETIMEOUT && !strncmp(priv->line, prefix, len))
            {
                result = smartsdr_reply(priv->line + len);
            }
        }

        if (result != -RIG_ETIMEOUT) { return result; }

        if (rig_monotonic_ms() >= deadline)
        {
            return wait ? -RIG_ETIMEOUT : RIG_OK;
        }
    }
}

static int smartsdr_send(RIG *rig, const char *command, int *seq)
{
    struct smartsdr_priv_data *priv = STATE(rig)->priv;
    char cmd[4096];

    if (priv->seqnum > 999999) { priv->seqnum = 0; }

    *seq = priv->seqnum++;
    int len = snprintf(cmd, sizeof(cmd), "C%d|%s\n", *seq, command);

    if (len < 0 || (size_t)len >= sizeof(cmd)) { return -RIG_ETRUNC; }

    return write_block(RIGPORT(rig), (unsigned char *)cmd, len);
}

static int smartsdr_transaction(RIG *rig, const char *command)
{
    int seq = -1;

    if (command)
    {
        int ret = smartsdr_send(rig, command, &seq);

        if (ret != RIG_OK) { return ret; }
    }

    return smartsdr_receive(rig, seq, 0);
}

static void smartsdr_reset_mode(RIG *rig)
{
    struct smartsdr_priv_data *priv = STATE(rig)->priv;
    priv->modeA = RIG_MODE_NONE;
    priv->filter_lo.known = priv->filter_hi.known = false;
    rig_invalidate_cache_mode(rig, RIG_VFO_A);
}

int smartsdr_open(RIG *rig)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[64];
    int loops = 20;
    ENTERFUNC;
    priv->used = 0;
    priv->freqA = 0;
    smartsdr_reset_mode(rig);
    // Once we've connected and hit here we should have two messages queued from the initial connect

    sprintf(cmd, "sub slice %d", priv->slicenum);
    //sprintf(cmd, "sub slice all");
    smartsdr_transaction(rig, cmd);

    do
    {
        hl_usleep(100 * 1000);
        smartsdr_transaction(rig, NULL);
    }
    while (priv->freqA == 0 && --loops > 0);

    //smartsdr_transaction(rig, "info", buf, sizeof(buf));
    //rig_debug(RIG_DEBUG_VERBOSE, "%s: info=%s", __func__, buf);

    RETURNFUNC(RIG_OK);
}

int smartsdr_close(RIG *rig)
{
    ENTERFUNC;

    RETURNFUNC(RIG_OK);
}

int smartsdr_cleanup(RIG *rig)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;

    ENTERFUNC;

    if (priv)
    {
        free(priv);
    }

    STATE(rig)->priv = NULL;

    RETURNFUNC(RIG_OK);
}

#if 0
typedef struct smartsdr_data_handler_args_s
{
    RIG *rig;
} smartsdr_data_handler_args;

typedef struct smartsdr_data_handler_priv_data_s
{
    pthread_t thread_id;
    smartsdr_data_handler_args args;
    int smartsdr_data_handler_thread_run;
} smartsdr_data_handler_priv_data;

void *smartsdr_data_handler(void *arg)
{
    struct smartsdr_priv_data *priv;
    struct smartsdr_data_handler_args_s *args =
        (struct smartsdr_data_handler_args_s *) arg;
    smartsdr_data_handler_priv_data *smartsdr_data_handler_priv;
    //RIG *rig = args->rig;
    //const struct rig_state *rs = STATE(rig);
    //int result;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: Starting morse data handler thread\n",
              __func__);

    while (priv->smartsdr_data_handler_priv_data->smartsdr_data_handler_thread_run)
    {
    }

    pthread_exit(NULL);
    return NULL;
}

static int smartsdr_data_handler_start(RIG *rig)
{
    struct smartsdr_priv_data *priv;
    smartsdr_data_handler_priv_data *smartsdr_data_handler_priv;

    ENTERFUNC;

    priv->smartsdr_data_handler_thread_run = 1;
    priv->smartsdr_data_handler_priv_data = calloc(1,
                                            sizeof(smartsdr_data_handler_priv_data));

    if (priv->smartsdr_data_handler_priv_data == NULL)
    {
        RETURNFUNC(-RIG_ENOMEM);
    }

    smartsdr_data_handler_priv = (smartsdr_data_handler_priv_data *)
                                 priv->smartsdr_data_handler_priv_data;
    smartsdr_data_handler_priv->args.rig = rig;
    int err = pthread_create(&smartsdr_data_handler_priv->thread_id, NULL,
                             smartsdr_data_handler, &smartsdr_data_handler_priv->args);

    if (err)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: pthread_create error: %s\n", __func__,
                  strerror(errno));
        RETURNFUNC(-RIG_EINTERNAL);
    }

    RETURNFUNC(RIG_OK);
    fset = 1500 post_demod_bypass = 0 rfgain = 24  tx_ant_list = ANT1, ANT2, XVTA,
    XVTB

}
#endif

/* Example response to "sub slice 0"
511+511+35
S67319A86|slice 0 in_use=1 sample_rate=24000 RF_frequency=10.137000 client_handle=0x76AF7C73 index_letter=A rit_on=0 rit_freq=0 xit_on=0 xit_freq=0 rxant=ANT2 mode=DIGU wide=0 filter_lo=0 filter_hi=3510 step=10 step_list=1,5,10,20,100,250,500,1000 agc_mode=fast agc_threshold=65 agc_off_level=10 pan=0x40000000 txant=ANT2 loopa=0 loopb=0 qsk=0 dax=1 dax_clients=1 lock=0 tx=1 active=1 audio_level=100 audio_pan=51 audio_mute=1 record=0 play=disabled record_time=0.0 anf=0 anf_level=0 nr=0 nr_level=0 nb=0 nb_lev direct=1 el=50 wnb=0 wnb_level=100 apf=0 apf_level=0 squelch=1 squelch_level=20 diversity=0 diversity_parent=0 diversity_child=0 diversity_index=1342177293 ant_list=ANT1,ANT2,RX_A,RX_B,XVTA,XVTB mode_list=LSB,USB,AM,CW,DIGL,DIGU,SAM,FM,NFM,DFM,RTTY fm_tone_mode=OFF fm_tone_value=67.0 fm_repeater_offset_freq=0.000000 tx_offset_freq=0.000000 repeater_offset_dir=SIMPLEX fm_tone_burst=0 fm_deviation=5000 dfm_pre_de_emphasis=0 post_demod_low=300 post_demod_high=3300 rtty_mark=2125 rtty_shift=170 digl_offset=2210 digu_offset=1500 post_demod_bypass=0 rfgain=24  tx_ant_list=ANT1,ANT2,XVTA,XVTB
S67319A86|waveform installed_list=
R0|0|
*/


int smartsdr_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct smartsdr_priv_data *priv = STATE(rig)->priv;
    char mhz[32];
    char cmd[80];
    int seq;
    int ret;

    /* A zero tune can move the slice even when the radio rejects it. */
    freq = round(freq);

    if (!isfinite(freq) || freq <= 0) { return -RIG_EINVAL; }

    ret = rigctl_format_decimal(mhz, sizeof(mhz), "%.6f", freq / 1e6);

    if (ret != RIG_OK) { return ret; }

    snprintf(cmd, sizeof(cmd), "slice tune %d %s autopan=1", priv->slicenum, mhz);

    /* Drain old status before tracking updates for this tune. */
    ret = smartsdr_receive(rig, -1, 0);

    if (ret != RIG_OK) { return ret; }

    unsigned int updates = priv->freq_updates;
    ret = smartsdr_send(rig, cmd, &seq);

    if (ret != RIG_OK) { return ret; }

    ret = smartsdr_receive(rig, seq, 1);

    if (ret == RIG_OK && updates == priv->freq_updates)
    {
        priv->freqA = freq;
    }

    return ret;
}

static struct smartsdr_edge smartsdr_parse_edge(const char *value)
{
    char *end;
    errno = 0;
    long hz = strtol(value, &end, 10);

    if (end == value || *end || errno == ERANGE || hz < INT_MIN || hz > INT_MAX)
    {
        return (struct smartsdr_edge){0};
    }

    return (struct smartsdr_edge){(int)hz, true};
}

static pbwidth_t smartsdr_width(const struct smartsdr_priv_data *priv)
{
    if (!priv->filter_lo.known || !priv->filter_hi.known)
    {
        return RIG_PASSBAND_NORMAL;
    }

    int64_t width = (int64_t)priv->filter_hi.hz - priv->filter_lo.hz;
    return width > 0 && width <= LONG_MAX ? (pbwidth_t)width : RIG_PASSBAND_NORMAL;
}

static int smartsdr_parse_S(RIG *rig, char *s, int count_for_tune)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    struct smartsdr_edge lo = {0}, hi = {0};
    bool released = false;
    rmode_t previous_mode = priv->modeA;
    freq_t freq;
    char mode[16];
    char state[16];
    char *body = strchr(s, '|');
    char *saveptr;
    char *p;
    int gotFreq = 0, gotMode = 0;
    int parsed;
    int retval = RIG_OK;

    if (!body) { return -RIG_EPROTO; }

    ++body;
    int slice = strncmp(body, "slice ", 6) == 0;

    if (slice)
    {
        if (body[6] != '0' + priv->slicenum || body[7] != ' ') { return RIG_OK; }

        body += 8;
    }
    else if (strncmp(body, "interlock ", 10) != 0)
    {
        return RIG_OK;
    }

    for (p = strtok_r(body, " ", &saveptr); p; p = strtok_r(NULL, " ", &saveptr))
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: parsing '%s'\n", __func__, p);

        if (!slice)
        {
            parsed = smartsdr_parse_status_value(p, "state=", state, sizeof(state));

            if (parsed < 0) { return parsed; }

            if (parsed) { priv->ptt = strcmp(state, "TRANSMITTING") == 0; }

            continue;
        }

        if (strncmp(p, "RF_frequency=", 13) == 0)
        {
            if (rigctl_parse_double(p + 13, RIGCTL_DECIMAL_DOT_ONLY, &freq) != RIG_OK
                    || freq <= 0 || !isfinite(freq * 1e6))
            {
                retval = -RIG_EPROTO;
                break;
            }

            priv->freqA = freq * 1e6;

            if (count_for_tune) { ++priv->freq_updates; }

            rig_debug(RIG_DEBUG_VERBOSE, "%s: got freq=%.0f\n", __func__, priv->freqA);
            gotFreq = 1;
            /* The core applies LO and calibration offsets on readback. */
            rig_set_cache_freq(rig, RIG_VFO_A, 0);
        }
        else if (strncmp(p, "filter_lo=", 10) == 0)
        {
            lo = smartsdr_parse_edge(p + 10);
        }
        else if (strncmp(p, "filter_hi=", 10) == 0)
        {
            hi = smartsdr_parse_edge(p + 10);
        }
        else if (strcmp(p, "in_use=0") == 0)
        {
            released = true;
        }
        else if ((parsed = smartsdr_parse_status_value(p, "mode=", mode,
            sizeof(mode))) != 0)
        {
            if (parsed < 0)
            {
                retval = parsed;
                break;
            }

            if (strcmp(mode, "USB") == 0) { priv->modeA = RIG_MODE_USB; }
            else if (strcmp(mode, "LSB") == 0) { priv->modeA = RIG_MODE_LSB; }
            else if (strcmp(mode, "DIGU") == 0) { priv->modeA = RIG_MODE_PKTUSB; }
            else if (strcmp(mode, "DIGL") == 0) { priv->modeA = RIG_MODE_PKTLSB; }
            else if (strcmp(mode, "AM") == 0) { priv->modeA = RIG_MODE_AM; }
            else if (strcmp(mode, "CW") == 0) { priv->modeA = RIG_MODE_CW; }
            else if (strcmp(mode, "SAM") == 0) { priv->modeA = RIG_MODE_SAM; }
            else if (strcmp(mode, "FM") == 0) { priv->modeA = RIG_MODE_FM; }
            else if (strcmp(mode, "FMN") == 0) { priv->modeA = RIG_MODE_FMN; }
            else if (strcmp(mode, "RTTY") == 0) { priv->modeA = RIG_MODE_RTTY; }
            else
            {
                priv->modeA = RIG_MODE_NONE;
                rig_debug(RIG_DEBUG_ERR, "%s: unknown mode=%s\n", __func__, mode);
                retval = -RIG_EPROTO;
                break;
            }

            gotMode = 1;
            rig_debug(RIG_DEBUG_VERBOSE, "%s: got mode=%s\n", __func__,
                      rig_strrmode(priv->modeA));
        }
        else if (sscanf(p, "tx=%d\n", &priv->tx) == 1)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: tx=%d\n", __func__, priv->tx);
        }
    }

    bool changed = previous_mode != RIG_MODE_NONE && previous_mode != priv->modeA;

    if (released || (changed && priv->modeA == RIG_MODE_NONE))
    {
        smartsdr_reset_mode(rig);
    }
    else if (lo.known || hi.known || gotMode)
    {
        /* Mode can follow the edges on the same line. A new mode recalls
         * its own filter, so never borrow an edge from the previous one. */
        if (lo.known || changed) { priv->filter_lo = lo; }
        if (hi.known || changed) { priv->filter_hi = hi; }

        rig_set_cache_mode(rig, RIG_VFO_A, priv->modeA, smartsdr_width(priv));
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s gotFreq=%d, gotMode=%d\n", __func__, gotFreq,
              gotMode);
    return retval;
}

int smartsdr_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    ENTERFUNC;
    /* Repeated slice subscriptions can interrupt audio. */
    smartsdr_transaction(rig, NULL);
    *freq = priv->freqA;

    RETURNFUNC(RIG_OK);
}

int smartsdr_reset(RIG *rig, reset_t reset)
{
    return -RIG_ENIMPL;
}

int smartsdr_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[64];
    char slicechar[] = { '?', 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H' };
    ENTERFUNC;

    if (priv->ptt && ptt) // abort ptt if we're already transmitting
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: abort PTT on slice %c, another slice has PTT control\n", __func__,
                  slicechar[priv->slicenum]);
        RETURNFUNC(-RIG_ENTARGET);
    }

    priv->ptt = ptt;

    if (ptt)
    {
        sprintf(cmd, "dax audio set %d tx=1", priv->slicenum + 1);
        smartsdr_transaction(rig, cmd);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: slice set answer: %s", __func__, cmd);
    }

    sprintf(cmd, "slice set %d tx=1", priv->slicenum);
    smartsdr_transaction(rig, cmd);
    sprintf(cmd, "xmit %d", ptt);
    smartsdr_transaction(rig, cmd);
    RETURNFUNC(RIG_OK);
}

int smartsdr_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    ENTERFUNC;
    smartsdr_transaction(rig, NULL);
    *ptt = 0;

    if (priv->tx)
    {
        *ptt = priv->ptt;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt=%d\n", __func__, *ptt);
    RETURNFUNC(RIG_OK);
}

int smartsdr_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[64];
    char *rmode = RIG_MODE_NONE;
    ENTERFUNC;

    switch (mode)
    {
    case RIG_MODE_CW: rmode = "CW"; break;

    case RIG_MODE_USB: rmode = "USB"; break;

    case RIG_MODE_LSB: rmode = "LSB"; break;

    case RIG_MODE_PKTUSB: rmode = "DIGU"; break;

    case RIG_MODE_PKTLSB: rmode = "DIGL"; break;

    case RIG_MODE_AM: rmode = "AM"; break;

    case RIG_MODE_FM: rmode = "FM"; break;

    case RIG_MODE_FMN: rmode = "FMN"; break;

    case RIG_MODE_SAM: rmode = "SAM"; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unknown mode=%s\n", __func__, rig_strrmode(mode));
    }

    sprintf(cmd, "slice set %d mode=%s", priv->slicenum, rmode);
    smartsdr_transaction(rig, cmd);

    if (width != RIG_PASSBAND_NOCHANGE)
    {
        sprintf(cmd, "filt %d 0 %ld", priv->slicenum, width);
    }

    RETURNFUNC(RIG_OK);
}

int smartsdr_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    ENTERFUNC;
    smartsdr_transaction(rig, NULL);
    *mode = priv->modeA;
    *width = smartsdr_width(priv);
    RETURNFUNC(RIG_OK);
}

#if 0
int sdr1k_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    rig_debug(RIG_DEBUG_TRACE, "%s: %s %d\n", __func__, rig_strlevel(level), val.i);

    switch (level)
    {
    case RIG_LEVEL_PREAMP:
        return set_bit(rig, L_EXT, 7, !(val.i == rig->caps->preamp[0]));
        int smartsdr_set_ptt(RIG * rig, vfo_t vfo, ptt_t ptt)
        break;

    default:
        return -RIG_EINVAL;
    }
}
#endif

int smartsdr_send_morse(RIG *rig, vfo_t vfo, const char *msg)
{
    ENTERFUNC;

    int retval;
    size_t msg_len = strlen(msg);
    size_t buf_len = msg_len + 20;

    char *newmsg = malloc(msg_len + 1);
    if (!newmsg)
        return -RIG_ENOMEM;

    memcpy(newmsg, msg, msg_len + 1); // Copy including null terminator

    for (size_t i = 0; newmsg[i] != '\0'; i++) {
        if (newmsg[i] == ' ') {
            newmsg[i] = 0x7f;
        }
    }

    char *cmd = malloc(buf_len);
    if (!cmd) {
        free(newmsg);
        return -RIG_ENOMEM;
    }

    snprintf(cmd, buf_len, "cwx send \"%s\"", newmsg);

    free(newmsg);

    retval = smartsdr_transaction(rig, cmd);

    free(cmd);

    RETURNFUNC(retval);
}


int smartsdr_stop_morse(RIG *rig, vfo_t vfo)
{
    int retval;
    char cmd[64];
    ENTERFUNC;

    sprintf(cmd, "cwx clear");
    retval = smartsdr_transaction(rig, cmd);

    RETURNFUNC(retval);

}
