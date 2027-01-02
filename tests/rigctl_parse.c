/*
 * rigctl_parse.c - (C) Stephane Fillod 2000-2011
 *                  (C) Nate Bargmann 2003,2006,2008,2010,2011,2012,2013
 *                  (C) Terry Embry 2008-2009
 *                  (C) The Hamlib Group 2002,2006,2007,2008,2009,2010,2011,2026
 *
 * This program tests/controls a radio using Hamlib.
 * It takes commands in interactive mode as well as
 * from command line options.
 *
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License along
 *   with this program; if not, write to the Free Software Foundation, Inc.,
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include "hamlib/config.h"

#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include "rig_tests.h"

// If true adds some debug statements to see flow of rigctl parsing
int debugflow = 0;

#ifdef HAVE_LIBREADLINE
#  if defined(HAVE_READLINE_READLINE_H)
#    include <readline/readline.h>
#  elif defined(HAVE_READLINE_H)    /* !defined(HAVE_READLINE_READLINE_H) */
#    include <readline.h>
#  else                             /* !defined(HAVE_READLINE_H) */
extern char *readline();
#  endif                            /* HAVE_READLINE_H */
#else
/* no readline */
#endif                              /* HAVE_LIBREADLINE */

#ifdef HAVE_READLINE_HISTORY
#  if defined(HAVE_READLINE_HISTORY_H)
#    include <readline/history.h>
#  elif defined(HAVE_HISTORY_H)
#    include <history.h>
#  else                             /* !defined(HAVE_HISTORY_H) */
extern void add_history();
extern int write_history();
extern int read_history();
#  endif                            /* defined(HAVE_READLINE_HISTORY_H) */
/* no history */
#endif                              /* HAVE_READLINE_HISTORY */


#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "rig_internal.h"
#include "misc.h"
#include "iofunc.h"
#include "riglist.h"
#include "sprintflst.h"
#include "rigctl_protocol.h"

#include "rigctl_parse.h"
#include "rigctld_stream.h"
#include "stream_convert.h"
#include "rigctld_client.h"

#ifdef HAVE_NETDB_H
#  include <netdb.h>
#endif

#include "stream.h"
#include "gps.h"
#include "gps_text.h"
#include "gps_time.h"
#include "kvparse.h"

/* Hash table implementation See:  http://uthash.sourceforge.net/ */
#include "uthash.h"

#define MAXNAMSIZ 32
#define MAXNBOPT 100    /* max number of different options */
#define MAXARGSZ 2047

#define ARG_IN1  0x01
#define ARG_OUT1 0x02
#define ARG_IN2  0x04
#define ARG_OUT2 0x08
#define ARG_IN3  0x10
#define ARG_OUT3 0x20
#define ARG_IN4  0x40
#define ARG_OUT4 0x80
#define ARG_OUT5 0x100
#define CMD_NO_RIG_LOCK 0x400
#define CMD_SENSITIVE 0x1000
#define CMD_PREAUTH 0x2000
#define ARG_IN_LINE 0x4000
#define ARG_NOVFO 0x8000

#define ARG_IN  (ARG_IN1|ARG_IN2|ARG_IN3|ARG_IN4)
#define ARG_OUT (ARG_OUT1|ARG_OUT2|ARG_OUT3|ARG_OUT4|ARG_OUT5)
#define RIGCTLD_PASSWORD_MAX_LENGTH 64

static int chk_vfo_executed;
static char rigctld_secret[HAMLIB_SECRET_LENGTH + 1];
int is_rigctld;
extern int lock_mode; // used by rigctld
extern powerstat_t rig_powerstat;
pthread_key_t thread_data_key;
static int thread_data_key_created;

/* The connection this thread serves, or NULL outside a daemon. rigctl and
 * the unit tests never create the key, and pthread_getspecific() on a key
 * that does not exist is undefined: on macOS key 0 is the thread itself. */
static struct handle_data *rigctl_connection(void)
{
    return thread_data_key_created ? pthread_getspecific(thread_data_key) : NULL;
}


/* variables for readline support */
#ifdef HAVE_LIBREADLINE
static char *input_line = (char *)NULL;
static char *result = (char *)NULL;
static char *parsed_input[sizeof(char *) * 5];
static const int have_rl = 1;

#ifdef HAVE_READLINE_HISTORY
static char *rp_hist_buf = (char *)NULL;
#endif

#else                               /* no readline */
static const int have_rl = 0;
#endif

#define STREAM_OPEN_MAX_KV 16

union rigctl_command_input
{
    channel_t channel;
    struct
    {
        struct hamlib_kv_pair pairs[STREAM_OPEN_MAX_KV];
        int count;
    } stream_open;
};


struct test_table
{
    unsigned char cmd;
    const char *name;
    int (*rig_routine)(RIG *,
                       FILE *,
                       const union rigctl_command_input *,
                       int,
                       int,
                       int *,
                       char,
                       int,
                       char,
                       const struct test_table *,
                       vfo_t,
                       const char *,
                       char *,
                       const char *);
    int flags;
    const char *arg1;
    char *arg2;
    const char *arg3;
    const char *arg4;
    const char *arg5;
    const char *arg6;
};


/* Antenna numbers on the command line are 1-based bits of ant_t. */
#define RIGCTL_ANT_MAX ((int)(sizeof(ant_t) * 8))

/* Parse a whole decimal number and check it against [min, max] before it is
 * narrowed to a smaller type; returns -1 for anything else. */
static int parse_long_in_range(const char *text, long min, long max,
                               long *out)
{
    char *endptr;
    long value;

    errno = 0;
    value = strtol(text, &endptr, 10);

    if (endptr == text || *endptr != '\0' || errno != 0
            || value < min || value > max)
    {
        return -1;
    }

    *out = value;
    return 0;
}

/* Antenna argument: a 1-based number, or 0 for the current antenna when
 * `lowest` is 0. */
static int parse_antenna_number(const char *arg, int lowest, int *ant)
{
    long value;

    if (parse_long_in_range(arg, lowest, RIGCTL_ANT_MAX, &value) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: antenna '%s' is not a number in %d..%d\n",
                  __func__, arg, lowest, RIGCTL_ANT_MAX);
        return -RIG_EINVAL;
    }

    *ant = (int)value;
    return RIG_OK;
}

#define CHKSCN1ARG(a) if ((a) != 1) { rig_debug(RIG_DEBUG_ERR,"%s: chkarg err\n", __func__);RETURNFUNC2(-RIG_EINVAL);} else do {} while(0)

#define ACTION(f) rigctl_##f
#define declare_proto_rig(f) static int (ACTION(f))(RIG *rig,           \
                                                    FILE *fout,         \
                                                    const union rigctl_command_input *prepared, \
                                                    int interactive,    \
                                                    int prompt,         \
                                                    int *vfo_opt,       \
                                                    char send_cmd_term, \
                                                    int ext_resp,       \
                                                    char resp_sep,      \
                                                    const struct test_table *cmd, \
                                                    vfo_t vfo,          \
                                                    const char *arg1,   \
                                                    char *arg2,   \
                                                    const char *arg3)

declare_proto_rig(set_freq);
declare_proto_rig(get_freq);
declare_proto_rig(set_rit);
declare_proto_rig(get_rit);
declare_proto_rig(set_xit);
declare_proto_rig(get_xit);
declare_proto_rig(set_mode);
declare_proto_rig(get_mode);
declare_proto_rig(get_modes);
declare_proto_rig(get_mode_bandwidths);
declare_proto_rig(set_vfo);
declare_proto_rig(get_vfo);
declare_proto_rig(get_rig_info);
declare_proto_rig(get_vfo_info);
declare_proto_rig(get_vfo_list);
declare_proto_rig(set_ptt);
declare_proto_rig(get_ptt);
declare_proto_rig(get_ptt);
declare_proto_rig(get_dcd);
declare_proto_rig(set_rptr_shift);
declare_proto_rig(get_rptr_shift);
declare_proto_rig(set_rptr_offs);
declare_proto_rig(get_rptr_offs);
declare_proto_rig(set_ctcss_tone);
declare_proto_rig(get_ctcss_tone);
declare_proto_rig(set_dcs_code);
declare_proto_rig(get_dcs_code);
declare_proto_rig(set_ctcss_sql);
declare_proto_rig(get_ctcss_sql);
declare_proto_rig(set_dcs_sql);
declare_proto_rig(get_dcs_sql);
declare_proto_rig(set_split_freq);
declare_proto_rig(get_split_freq);
declare_proto_rig(set_split_mode);
declare_proto_rig(get_split_mode);
declare_proto_rig(set_split_freq_mode);
declare_proto_rig(get_split_freq_mode);
declare_proto_rig(set_split_vfo);
declare_proto_rig(get_split_vfo);
declare_proto_rig(set_ts);
declare_proto_rig(get_ts);
declare_proto_rig(power2mW);
declare_proto_rig(mW2power);
declare_proto_rig(set_level);
declare_proto_rig(get_level);
declare_proto_rig(set_func);
declare_proto_rig(get_func);
declare_proto_rig(set_parm);
declare_proto_rig(get_parm);
declare_proto_rig(set_bank);
declare_proto_rig(set_mem);
declare_proto_rig(get_mem);
declare_proto_rig(vfo_op);
declare_proto_rig(scan);
declare_proto_rig(set_channel);
declare_proto_rig(get_channel);
declare_proto_rig(set_trn);
declare_proto_rig(get_trn);
declare_proto_rig(get_info);
declare_proto_rig(dump_caps);
declare_proto_rig(dump_conf);
declare_proto_rig(dump_state);
declare_proto_rig(set_ant);
declare_proto_rig(get_ant);
declare_proto_rig(reset);
declare_proto_rig(send_morse);
declare_proto_rig(stop_morse);
declare_proto_rig(wait_morse);
declare_proto_rig(send_voice_mem);
declare_proto_rig(stop_voice_mem);
declare_proto_rig(send_cmd);
declare_proto_rig(set_powerstat);
declare_proto_rig(get_powerstat);
declare_proto_rig(send_dtmf);
declare_proto_rig(recv_dtmf);
declare_proto_rig(chk_vfo);
declare_proto_rig(set_vfo_opt);
declare_proto_rig(set_twiddle);
declare_proto_rig(get_twiddle);
declare_proto_rig(set_uplink);
declare_proto_rig(set_cache);
declare_proto_rig(get_cache);
declare_proto_rig(halt);
declare_proto_rig(pause);
declare_proto_rig(password);
//declare_proto_rig(set_password);
declare_proto_rig(set_clock);
declare_proto_rig(get_clock);
declare_proto_rig(get_position);
declare_proto_rig(get_time);
declare_proto_rig(set_separator);
declare_proto_rig(get_separator);
declare_proto_rig(set_lock_mode);
declare_proto_rig(get_lock_mode);
declare_proto_rig(send_raw);
declare_proto_rig(client_version);
declare_proto_rig(hamlib_version);
declare_proto_rig(test);
declare_proto_rig(cm108_get_bit);
declare_proto_rig(cm108_set_bit);
declare_proto_rig(set_conf);
declare_proto_rig(get_conf);
declare_proto_rig(stream_caps);
declare_proto_rig(stream_open);
declare_proto_rig(stream_close);
declare_proto_rig(stream_status);
declare_proto_rig(stream_pause);
declare_proto_rig(stream_resume);
declare_proto_rig(stream_mute);
declare_proto_rig(stream_unmute);
declare_proto_rig(stream_metadata_read);
declare_proto_rig(stream_drain);
declare_proto_rig(stream_list);


/*
 * convention: upper case cmd is set, lowercase is get
 *
 * NB: 'q' 'Q' '?' are reserved by interactive mode interface
 */
static struct test_table test_list[] =
{
#if 0 // implement set_freq VFO later if it can be detected
    { 'F',  "set_freq",         ACTION(set_freq),       ARG_IN1 | ARG_OUT1, "Frequency" },
    { 'f',  "get_freq",         ACTION(get_freq),       ARG_OUT, "Frequency", "VFO" },
#else
    { 'F',  "set_freq",         ACTION(set_freq),       ARG_IN1, "Frequency" },
#endif
    { 'f',  "get_freq",         ACTION(get_freq),       ARG_OUT, "Frequency" },
    { 'M',  "set_mode",         ACTION(set_mode),       ARG_IN, "Mode", "Passband" },
    { 'm',  "get_mode",         ACTION(get_mode),       ARG_OUT, "Mode", "Passband" },
    { 'I',  "set_split_freq",   ACTION(set_split_freq), ARG_IN, "TX Frequency" },
    { 'i',  "get_split_freq",   ACTION(get_split_freq), ARG_OUT, "TX Frequency" },
    { 'X',  "set_split_mode",   ACTION(set_split_mode), ARG_IN, "TX Mode", "TX Passband" },
    { 'x',  "get_split_mode",   ACTION(get_split_mode), ARG_OUT, "TX Mode", "TX Passband" },
    { 'K',  "set_split_freq_mode",  ACTION(set_split_freq_mode), ARG_IN,    "TX Frequency", "TX Mode", "TX Passband" },
    { 'k',  "get_split_freq_mode",  ACTION(get_split_freq_mode), ARG_OUT,   "TX Frequency", "TX Mode", "TX Passband" },
    { 'S',  "set_split_vfo",    ACTION(set_split_vfo),  ARG_IN, "Split", "TX VFO" },
    { 's',  "get_split_vfo",    ACTION(get_split_vfo),  ARG_OUT, "Split", "TX VFO" },
    { 'N',  "set_ts",           ACTION(set_ts),         ARG_IN, "Tuning Step" },
    { 'n',  "get_ts",           ACTION(get_ts),         ARG_OUT, "Tuning Step" },
    { 'L',  "set_level",        ACTION(set_level),      ARG_IN, "Level", "Level Value" },
    { 'l',  "get_level",        ACTION(get_level),      ARG_IN1 | ARG_OUT2, "Level", "Level Value" },
    { 'U',  "set_func",         ACTION(set_func),       ARG_IN, "Func", "Func Status" },
    { 'u',  "get_func",         ACTION(get_func),       ARG_IN1 | ARG_OUT2, "Func", "Func Status" },
    { 'P',  "set_parm",         ACTION(set_parm),       ARG_IN  | ARG_NOVFO, "Parm", "Parm Value" },
    { 'p',  "get_parm",         ACTION(get_parm),       ARG_IN1 | ARG_OUT2 | ARG_NOVFO, "Parm", "Parm Value" },
    { 'G',  "vfo_op",           ACTION(vfo_op),         ARG_IN, "Mem/VFO Op" },
    { 'g',  "scan",             ACTION(scan),           ARG_IN, "Scan Fct", "Scan Channel" },
    { 'A',  "set_trn",          ACTION(set_trn),        ARG_IN  | ARG_NOVFO, "Transceive" },
    { 'a',  "get_trn",          ACTION(get_trn),        ARG_OUT | ARG_NOVFO, "Transceive" },
    { 'R',  "set_rptr_shift",   ACTION(set_rptr_shift), ARG_IN, "Repeater Shift" },
    { 'r',  "get_rptr_shift",   ACTION(get_rptr_shift), ARG_OUT, "Repeater Shift" },
    { 'O',  "set_rptr_offs",    ACTION(set_rptr_offs),  ARG_IN, "Repeater Offset" },
    { 'o',  "get_rptr_offs",    ACTION(get_rptr_offs),  ARG_OUT, "Repeater Offset" },
    { 'C',  "set_ctcss_tone",   ACTION(set_ctcss_tone), ARG_IN, "CTCSS Tone" },
    { 'c',  "get_ctcss_tone",   ACTION(get_ctcss_tone), ARG_OUT, "CTCSS Tone" },
    { 'D',  "set_dcs_code",     ACTION(set_dcs_code),   ARG_IN, "DCS Code" },
    { 'd',  "get_dcs_code",     ACTION(get_dcs_code),   ARG_OUT, "DCS Code" },
    { 0x90, "set_ctcss_sql",    ACTION(set_ctcss_sql),  ARG_IN, "CTCSS Squelch" },
    { 0x91, "get_ctcss_sql",    ACTION(get_ctcss_sql),  ARG_OUT, "CTCSS Squelch" },
    { 0x92, "set_dcs_sql",      ACTION(set_dcs_sql),    ARG_IN, "DCS Squelch" },
    { 0x93, "get_dcs_sql",      ACTION(get_dcs_sql),    ARG_OUT, "DCS Squelch" },
    //
    //{ 'V',  "set_vfo",          ACTION(set_vfo),        ARG_IN  | ARG_NOVFO | ARG_OUT, "VFO" },
    { 'V',  "set_vfo",          ACTION(set_vfo),        ARG_IN  | ARG_NOVFO, "VFO" },
    { 'v',  "get_vfo",          ACTION(get_vfo),        ARG_NOVFO | ARG_OUT, "VFO" },
    { 'T',  "set_ptt",          ACTION(set_ptt),        ARG_IN, "PTT" },
    { 't',  "get_ptt",          ACTION(get_ptt),        ARG_OUT, "PTT" },
    { 'E',  "set_mem",          ACTION(set_mem),        ARG_IN, "Memory#" },
    { 'e',  "get_mem",          ACTION(get_mem),        ARG_OUT, "Memory#" },
    { 'H',  "set_channel",      ACTION(set_channel),    ARG_IN  | ARG_NOVFO, "Channel"},
    { 'h',  "get_channel",      ACTION(get_channel),    ARG_IN  | ARG_NOVFO, "Channel", "Read Only" },
    { 'B',  "set_bank",         ACTION(set_bank),       ARG_IN, "Bank" },
    { '_',  "get_info",         ACTION(get_info),       ARG_OUT | ARG_NOVFO, "Info" },
    { 'J',  "set_rit",          ACTION(set_rit),        ARG_IN, "RIT" },
    { 'j',  "get_rit",          ACTION(get_rit),        ARG_OUT, "RIT" },
    { 'Z',  "set_xit",          ACTION(set_xit),        ARG_IN, "XIT" },
    { 'z',  "get_xit",          ACTION(get_xit),        ARG_OUT, "XIT" },
    { 'Y',  "set_ant",          ACTION(set_ant),        ARG_IN, "Antenna", "Option" },
    { 'y',  "get_ant",          ACTION(get_ant),        ARG_IN1 | ARG_OUT2, "AntCurr", "Option", "AntTx", "AntRx" },
    { 0x87, "set_powerstat",    ACTION(set_powerstat),  ARG_IN  | ARG_NOVFO, "Power Status" },
    { 0x88, "get_powerstat",    ACTION(get_powerstat),  ARG_OUT | ARG_NOVFO, "Power Status" },
    { 0x89, "send_dtmf",        ACTION(send_dtmf),      ARG_IN | ARG_NOVFO, "Digits" },
    { 0x8a, "recv_dtmf",        ACTION(recv_dtmf),      ARG_OUT | ARG_NOVFO, "Digits" },
    { 'w',  "send_cmd",         ACTION(send_cmd),       ARG_IN1 | ARG_IN_LINE | ARG_OUT2 | ARG_NOVFO, "Command", "Reply" },
    { 'W',  "send_cmd_rx",      ACTION(send_cmd),       ARG_IN | ARG_OUT2 | ARG_NOVFO, "Command", "Reply"},
    { '*',  "reset",            ACTION(reset),          ARG_IN | ARG_NOVFO, "Reset" },
    { 'b',  "send_morse",       ACTION(send_morse),     ARG_IN | ARG_NOVFO  | ARG_IN_LINE, "Morse" },
    { 0xbb, "stop_morse",       ACTION(stop_morse),     ARG_NOVFO},
    { 0xbc, "wait_morse",       ACTION(wait_morse),     ARG_NOVFO},
    { 0x94, "send_voice_mem",   ACTION(send_voice_mem), ARG_NOVFO | ARG_IN, "Voice Mem#" },
    { 0xab, "stop_voice_mem",   ACTION(stop_voice_mem), ARG_NOVFO},
    { 0x8b, "get_dcd",          ACTION(get_dcd),        ARG_OUT | ARG_NOVFO, "DCD" },
    { 0x97, "uplink",           ACTION(set_uplink),     ARG_IN | ARG_NOVFO, "1=Sub,2=Main" },
    { 0x8d, "set_twiddle",      ACTION(set_twiddle),    ARG_IN  | ARG_NOVFO, "Timeout (secs)" },
    { 0x8e, "get_twiddle",      ACTION(get_twiddle),    ARG_OUT | ARG_NOVFO, "Timeout (secs)" },
    { 0x95, "set_cache",        ACTION(set_cache),      ARG_IN | ARG_NOVFO, "Timeout (msecs)" },
    { 0x96, "get_cache",        ACTION(get_cache),      ARG_OUT | ARG_NOVFO, "Timeout (msecs)" },
    { '2',  "power2mW",         ACTION(power2mW),       ARG_IN1 | ARG_IN2 | ARG_IN3 | ARG_OUT1 | ARG_NOVFO, "Power [0.0..1.0]", "Frequency", "Mode", "Power mW" },
    { '4',  "mW2power",         ACTION(mW2power),       ARG_IN1 | ARG_IN2 | ARG_IN3 | ARG_OUT1 | ARG_NOVFO, "Power mW", "Freq", "Mode", "Power [0.0..1.0]" },
    { '1',  "dump_caps",        ACTION(dump_caps),      ARG_NOVFO },
    { '3',  "dump_conf",        ACTION(dump_conf),      ARG_NOVFO },
    { 0x8f, "dump_state",       ACTION(dump_state),     ARG_OUT | ARG_NOVFO | CMD_PREAUTH },
    { 0xf0, "chk_vfo",          ACTION(chk_vfo),        ARG_NOVFO | CMD_PREAUTH, "ChkVFO" },   /* rigctld only--check for VFO mode */
    { 0xf2, "set_vfo_opt",      ACTION(set_vfo_opt),    ARG_NOVFO | ARG_IN, "Status" }, /* turn vfo option on/off */
    { 0xf3, "get_vfo_info",     ACTION(get_vfo_info),   ARG_IN1 | ARG_NOVFO | ARG_OUT5, "VFO", "Freq", "Mode", "Width", "Split", "SatMode" }, /* get several vfo parameters at once */
    { 0xf5, "get_rig_info",     ACTION(get_rig_info),   ARG_NOVFO | ARG_OUT, "RigInfo" }, /* get several vfo parameters at once */
    { 0xf4, "get_vfo_list",    ACTION(get_vfo_list),   ARG_OUT | ARG_NOVFO, "VFOs" },
    { 0xf6, "get_modes",       ACTION(get_modes),   ARG_OUT | ARG_NOVFO, "Modes" },
//    { 0xf9, "get_clock",        ACTION(get_clock),      ARG_IN | ARG_NOVFO, "local/utc" },
    { 0xf9, "get_clock",        ACTION(get_clock),      ARG_NOVFO },
    { 0xf8, "set_clock",        ACTION(set_clock),      ARG_IN | ARG_NOVFO, "local or utc or YYYY-MM-DDTHH:MM:SS.sss+ZZ or YYYY-MM-DDTHH:MM+ZZ" },
    { 0xfa, "get_position",     ACTION(get_position),   ARG_OUT | ARG_NOVFO, "Latitude", "Longitude", "Altitude" },
    { 0xfb, "get_time",         ACTION(get_time),       ARG_OUT | ARG_NOVFO, "UTC", "Source", "Accuracy" },
    { 0xf1, "halt",             ACTION(halt),           ARG_NOVFO },   /* rigctld only--halt the daemon */
    { 0x8c, "pause",            ACTION(pause),          ARG_IN | ARG_NOVFO | CMD_NO_RIG_LOCK, "Seconds" },
    { 0x98, "password",         ACTION(password),       ARG_IN | ARG_NOVFO | CMD_PREAUTH | CMD_SENSITIVE, "Password" },
//    { 0x99, "set_password",     ACTION(set_password),   ARG_IN | ARG_NOVFO, "Password" },
    { 0xa0, "set_separator",     ACTION(set_separator), ARG_IN | ARG_NOVFO, "Separator" },
    { 0xa1, "get_separator",     ACTION(get_separator), ARG_NOVFO, "Separator" },
    { 0xa2, "set_lock_mode",     ACTION(set_lock_mode), ARG_IN | ARG_NOVFO, "Locked" },
    { 0xa3, "get_lock_mode",     ACTION(get_lock_mode), ARG_NOVFO, "Locked" },
    { 0xf7, "get_mode_bandwidths", ACTION(get_mode_bandwidths),   ARG_IN | ARG_NOVFO, "Mode" },
    { 0xa4, "send_raw",          ACTION(send_raw), ARG_NOVFO | ARG_IN1 | ARG_IN2 | ARG_OUT3, "Terminator", "Command", "Send raw answer" },
    { 0xa5, "client_version",    ACTION(client_version), ARG_NOVFO | ARG_IN1, "Version", "Client version" },
    { 0xa8, "hamlib_version",    ACTION(hamlib_version), ARG_NOVFO },
    { 0xaa, "set_gpio",    ACTION(cm108_set_bit), ARG_NOVFO | ARG_IN, "GPIO#", "0/1" },
    { 0xa9, "get_gpio",    ACTION(cm108_get_bit), ARG_NOVFO | ARG_IN1 | ARG_OUT1, "GPIO#", "0/1" },
    { 0xac, "set_conf",    ACTION(set_conf), ARG_NOVFO | ARG_IN, "Token", "Token Value" },
    { 0xad, "get_conf",    ACTION(get_conf), ARG_NOVFO | ARG_IN1 | ARG_OUT2, "Token", "Value"},
    { 0xa7, "test",    ACTION(test), ARG_NOVFO | ARG_IN, "routine" },
    { 0xb0, "stream_caps",   ACTION(stream_caps),   ARG_OUT | ARG_NOVFO | CMD_PREAUTH },
    { 0xb1, "stream_open",  ACTION(stream_open),   ARG_IN1 | ARG_IN2 | ARG_IN3 | ARG_OUT | ARG_NOVFO, "Type", "Format", "Rate" },
    { 0xb2, "stream_close", ACTION(stream_close),  ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xb3, "stream_status",       ACTION(stream_status),       ARG_IN1 | ARG_OUT | ARG_NOVFO, "Stream ID" },
    { 0xb4, "stream_pause",        ACTION(stream_pause),        ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xb5, "stream_resume",       ACTION(stream_resume),       ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xb6, "stream_mute",         ACTION(stream_mute),         ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xb7, "stream_unmute",       ACTION(stream_unmute),       ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xb8, "stream_metadata_read", ACTION(stream_metadata_read), ARG_IN1 | ARG_OUT | ARG_NOVFO, "Stream ID" },
    { 0xb9, "stream_drain",        ACTION(stream_drain),        ARG_IN1 | ARG_NOVFO, "Stream ID" },
    { 0xba, "stream_list",         ACTION(stream_list),         ARG_OUT | ARG_NOVFO },
    { 0x00, "", NULL },
};


static struct test_table *find_cmd_entry(int cmd)
{
    int i;

    for (i = 0; test_list[i].cmd != 0x00; i++)
    {
        if (test_list[i].cmd == cmd)
        {
            break;
        }
    }

    if (test_list[i].cmd == 0x00)
    {
        return NULL;
    }

    return &test_list[i];
}


/* Structure for hash table provided by uthash.h
 *
 * Structure and hash functions patterned after/copied from example.c
 * distributed with the uthash package. See:  http://uthash.sourceforge.net/
 */
struct mod_lst
{
    int id;                 /* caps->rig_model This is the hash key */
    char mfg_name[32];      /* caps->mfg_name */
    char model_name[32];    /* caps->model_name */
    char version[32];       /* caps->version */
    char status[32];        /* caps->status */
    char macro_name[32];        /* caps->status */
    UT_hash_handle hh;      /* makes this structure hashable */
};


/* Hash declaration.  Must be initialized to NULL */
struct mod_lst *models = NULL;


/* Add model information to the hash */
void hash_add_model(int id,
                    const char *mfg_name,
                    const char *model_name,
                    const char *version,
                    const char *status,
                    const char *macro_name)
{
    struct mod_lst *s;

    s = (struct mod_lst *)calloc(1, sizeof(struct mod_lst));

    s->id = id;
    SNPRINTF(s->mfg_name, sizeof(s->mfg_name), "%s", mfg_name);
    SNPRINTF(s->model_name, sizeof(s->model_name), "%s", model_name);
    SNPRINTF(s->version, sizeof(s->version), "%s", version);
    SNPRINTF(s->status, sizeof(s->status), "%s", status);
    SNPRINTF(s->macro_name, sizeof(s->macro_name), "%s", macro_name);

    HASH_ADD_INT(models, id, s);    /* id: name of key field */
}


/* Hash sorting functions */
int hash_model_id_sort(struct mod_lst *a, struct mod_lst *b)
{
    return (a->id > b->id);
}


void hash_sort_by_model_id()
{
    if (models != NULL)
    {
        HASH_SORT(models, hash_model_id_sort);
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: models empty?\n", __func__);
    }
}


/* Delete hash */
void hash_delete_all()
{
    struct mod_lst *current_model, *tmp;

    HASH_ITER(hh, models, current_model, tmp)
    {
        HASH_DEL(models, current_model);    /* delete it (models advances to next) */
        free(current_model);                /* free it */
    }
}


// modifies s to remove quotes
static void strip_quotes(char *s)
{
    char *s2;
    char *p;

    if (s[0] != '\"') { return; } // no quotes

    s2 = strdup(&s[1]);
    p = strrchr(s2, '"');

    if (p) { *p = 0; }

    strcpy(s, s2);
    free(s2);
}

#ifdef HAVE_LIBREADLINE
/* Frees allocated memory and sets pointers to NULL before calling readline
 * and then parses the input into space separated tokens.
 */
static void rp_getline(const char *s)
{
    /* free allocated memory and set pointers to NULL */
    if (input_line)
    {
        free(input_line);
        input_line = (char *)NULL;
    }

    if (result)
    {
        result = (char *)NULL;
    }

    for (int i = 0; i < 5; i++)
    {
        parsed_input[i] = NULL;
    }

    /* Action!  Returns typed line with newline stripped. */
    input_line = readline(s);
}
#endif

/*
 * TODO: use Lex?
 */
static char parse_arg(const char *arg)
{
    for (int i = 0; test_list[i].cmd != 0x00; i++)
    {
        if (!strncmp(arg, test_list[i].name, MAXNAMSIZ))
        {
            return test_list[i].cmd;
        }
    }

    return 0;
}


/*
 * This scanf works even in presence of signals (timer, SIGIO, ..)
 */
static int scanfc(FILE *fin, const char *format, void *p)
{
    do
    {
        int ret;
        *(char *)p = 0;

        errno = 0;

        ret = fscanf(fin, format, p);

        if (ret == EOF && ferror(fin) && errno == EINTR)
        {
            clearerr(fin);
            continue;
        }

        if (ret < 1) { rig_debug(RIG_DEBUG_TRACE, "%s: ret=%d\n", __func__, ret); }

        if (ferror(fin))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: errno=%d, %s\n", __func__, errno,
                      strerror(errno));
        }

        return ret;
    }
    while (1);
}

static int read_long_command_name(FILE *fin, char *name, size_t name_size)
{
    size_t length = 0;
    int too_long = 0;
    int c;

    name[0] = '\0';

    while (1)
    {
        errno = 0;
        c = fgetc(fin);

        if (c == EOF)
        {
            if (ferror(fin) && errno == EINTR)
            {
                clearerr(fin);
                continue;
            }

            if (ferror(fin))
            {
                rig_debug(RIG_DEBUG_ERR, "%s: errno=%d, %s\n", __func__, errno,
                          strerror(errno));
                return RIGCTL_PARSE_ERROR;
            }

            break;
        }

        if (isspace((unsigned char)c))
        {
            if (ungetc(c, fin) == EOF)
            {
                return RIGCTL_PARSE_ERROR;
            }

            break;
        }

        if (length + 1 < name_size)
        {
            name[length++] = (char)c;
        }
        else
        {
            too_long = 1;
        }
    }

    name[length] = '\0';

    return length > 0 && !too_long ? RIG_OK : -RIG_EINVAL;
}

static int parse_protocol_freq(const char *token, freq_t *value)
{
    return rigctl_parse_double(token, RIGCTL_DECIMAL_DOT_OR_COMMA, value) == RIG_OK;
}

static int scan_protocol_freq(FILE *fin, freq_t *value)
{
    char token[128];

    if (scanfc(fin, "%127s", token) != 1)
    {
        return 0;
    }

    return parse_protocol_freq(token, value);
}

static int print_protocol_decimal(FILE *fout, const char *format, double value)
{
    char buffer[64];
    int status;

    status = rigctl_format_decimal(buffer, sizeof(buffer), format, value);

    if (status == RIG_OK)
    {
        fputs(buffer, fout);
    }

    return status;
}

static int format_protocol_freq(char *buffer, size_t buffer_size, freq_t freq)
{
    const char *unit;
    double value;
    int decimal_places = 10;
    char format[8];
    int length;
    int status;
    size_t used;

    if (freq >= GHz(1) || freq <= -GHz(1))
    {
        unit = "GHz";
        value = freq / GHz(1);
    }
    else if (freq >= MHz(1) || freq <= -MHz(1))
    {
        unit = "MHz";
        value = freq / MHz(1);
        decimal_places = 7;
    }
    else if (freq >= kHz(1) || freq <= -kHz(1))
    {
        unit = "kHz";
        value = freq / kHz(1);
        decimal_places = 4;
    }
    else
    {
        unit = "Hz";
        value = freq;
        decimal_places = 1;
    }

    snprintf(format, sizeof(format), "%%.%df", decimal_places);
    status = rigctl_format_decimal(buffer, buffer_size, format, value);

    if (status != RIG_OK)
    {
        return status;
    }

    used = strlen(buffer);
    length = snprintf(buffer + used, buffer_size - used, " %s", unit);
    return length < 0 ? -RIG_EPROTO
           : (size_t)length >= buffer_size - used ? -RIG_ETRUNC : RIG_OK;
}

static int parse_clock_offset(const char *token, int *utc_offset)
{
    int hours;
    int minutes = 0;
    int sign;
    size_t length;

    if (token == NULL || utc_offset == NULL || (token[0] != '+' && token[0] != '-'))
    {
        return -RIG_EINVAL;
    }

    length = strlen(token);

    if (length != 3 && length != 5 && length != 6)
    {
        return -RIG_EINVAL;
    }

    if (!isdigit((unsigned char)token[1]) || !isdigit((unsigned char)token[2]))
    {
        return -RIG_EINVAL;
    }

    sign = token[0] == '-' ? -1 : 1;
    hours = (token[1] - '0') * 10 + token[2] - '0';

    if (length == 5)
    {
        if (!isdigit((unsigned char)token[3]) || !isdigit((unsigned char)token[4]))
        {
            return -RIG_EINVAL;
        }

        minutes = (token[3] - '0') * 10 + token[4] - '0';
    }
    else if (length == 6)
    {
        if (token[3] != ':' || !isdigit((unsigned char)token[4])
                || !isdigit((unsigned char)token[5]))
        {
            return -RIG_EINVAL;
        }

        minutes = (token[4] - '0') * 10 + token[5] - '0';
    }

    if (hours > 23 || minutes > 59)
    {
        return -RIG_EINVAL;
    }

    *utc_offset = sign * (hours * 100 + minutes);
    return RIG_OK;
}

static int parse_protocol_clock(const char *timestamp, int *year, int *month,
                                int *day, int *hour, int *minute, int *second,
                                double *msec, int *utc_offset)
{
    const char *offset;
    char fraction[32];
    int fields;
    int position;

    if (timestamp == NULL || year == NULL || month == NULL || day == NULL
            || hour == NULL || minute == NULL || second == NULL || msec == NULL
            || utc_offset == NULL || strlen(timestamp) < 19)
    {
        return -RIG_EINVAL;
    }

    if (timestamp[4] != '-' || timestamp[7] != '-' || timestamp[10] != 'T'
            || timestamp[13] != ':')
    {
        return -RIG_EINVAL;
    }

    if (timestamp[16] == '+' || timestamp[16] == '-')
    {
        fields = sscanf(timestamp, "%4d-%2d-%2dT%2d:%2d%n", year, month, day,
                        hour, minute, &position);
        *second = 0;
        *msec = 0;
        offset = timestamp + 16;
    }
    else if (timestamp[19] == '+' || timestamp[19] == '-')
    {
        fields = sscanf(timestamp, "%4d-%2d-%2dT%2d:%2d:%2d%n", year, month, day,
                        hour, minute, second, &position);
        *msec = 0;
        offset = timestamp + 19;
    }
    else
    {
        size_t fraction_length;

        fields = sscanf(timestamp, "%4d-%2d-%2dT%2d:%2d:%2d%n", year, month, day,
                        hour, minute, second, &position);

        if (timestamp[19] != '.')
        {
            return -RIG_EINVAL;
        }

        offset = timestamp + 19;

        while (*offset != '+' && *offset != '-' && *offset != '\0')
        {
            ++offset;
        }

        fraction_length = (size_t)(offset - (timestamp + 19));

        if (fraction_length == 0 || fraction_length >= sizeof(fraction))
        {
            return -RIG_EINVAL;
        }

        memcpy(fraction, timestamp + 19, fraction_length);
        fraction[fraction_length] = '\0';

        if (rigctl_parse_double(fraction, RIGCTL_DECIMAL_DOT_ONLY, msec) != RIG_OK)
        {
            return -RIG_EINVAL;
        }
    }

    if (fields != (timestamp[16] == '+' || timestamp[16] == '-' ? 5 : 6)
            || position != (timestamp[16] == '+' || timestamp[16] == '-' ? 16 : 19))
    {
        return -RIG_EINVAL;
    }

    return parse_clock_offset(offset, utc_offset);
}

#define PRINT_PROTOCOL_DECIMAL(format, value) \
    do { \
        int protocol_status = print_protocol_decimal(fout, format, value); \
        if (protocol_status != RIG_OK) { RETURNFUNC2(protocol_status); } \
    } while (0)


/*
 * function to get the next word from the command line or from stdin
 * until stdin exhausted. stdin is read if the special token '-' is
 * found on the command line.
 *
 * returns EOF when words exhausted
 * returns <0 is error number
 * returns >=0 when successful
 */
static int next_word(char *buffer, int argc, char *argv[], int newline,
                     FILE *fin, FILE *fout, int sensitive)
{
    int ret;
    char c;
    static int reading_stdin;

    if (!reading_stdin)
    {
        if (optind >= argc)
        {
            return EOF;
        }
        else if (newline && '-' == argv[optind][0] && 1 == strlen(argv[optind]))
        {
            ++optind;
            reading_stdin = 1;
        }
    }

    if (reading_stdin)
    {
        char stdin_format[32];
        SNPRINTF(stdin_format, sizeof(stdin_format), " %%c%%%d[^ \t\n#]",
                 MAXARGSZ - 1);

        do
        {
            do
            {
                ret = fscanf(fin, stdin_format, &c, &buffer[1]);
            }
            while (EINTR == ret);

            if (ret > 0 && '#' == c)
            {
                do
                {
                    ret = fscanf(fin, "%*[^\n]");
                }
                while (EINTR == ret);   /* consume comments */

                ret = 0;
            }
        }
        while (!ret);

        if (EOF == ret)
        {
            reading_stdin = 0;
        }
        else if (ret < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "scanf: %s\n", strerror(errno));
            reading_stdin = 0;
        }
        else
        {
            buffer[0] = c;
            buffer[1 == ret ? 1 : MAXARGSZ] = '\0';

            if (newline)
            {
                fputc('\n', fout);
            }

            fputs(sensitive ? "<redacted>" : buffer, fout);
            fputc(' ', fout);
        }
    }

    if (!reading_stdin)
    {
        if (optind < argc)
        {
            strncpy(buffer, argv[optind++], MAXARGSZ);
            buffer[MAXARGSZ] = '\0';
            ret = 1;
        }
        else
        {
            ret = EOF;
        }
    }

    return ret;
}


#define fprintf_flush(f, a...)        \
    ({ fprintf((f), a);               \
       fflush((f));                   \
                                      \
    })


/* Return `retcode` after marking it as a failure of the request or of the
 * daemon's own setup, so rigctld reports it without reopening the rig. */
static int request_failure(int retcode)
{
    struct handle_data *connection = rigctl_connection();

    if (connection)
    {
        connection->request_failed = 1;
    }

    return retcode;
}


void rigctl_parse_init(/* int threaded */)
{
    int retval;

    retval = pthread_key_create(&thread_data_key, NULL);
    thread_data_key_created = retval == 0;

    if (retval != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Thread data key not created\n", __func__);
    }

    return;
}

int rigctld_password_configure(const char *password,
                               char secret[HAMLIB_SECRET_LENGTH + 1])
{
    if (secret == NULL)
    {
        return -RIG_EINVAL;
    }

    secret[0] = '\0';

    if (password == NULL || password[0] == '\0'
            || strlen(password) > RIGCTLD_PASSWORD_MAX_LENGTH)
    {
        return -RIG_EINVAL;
    }

    rig_password_generate_secret(password, rigctld_secret);

    if (rigctld_secret[0] == '\0')
    {
        return -RIG_EINTERNAL;
    }

    memcpy(secret, rigctld_secret, sizeof(rigctld_secret));
    return RIG_OK;
}

int rigctld_password_is_enabled(void)
{
    return rigctld_secret[0] != '\0';
}

int rigctl_refresh_powerstat(RIG *rig)
{
    powerstat_t powerstat;
    int retcode;

    if (!rig || STATE(rig)->comm_state == 0)
    {
        return -RIG_ENAVAIL;
    }

    retcode = rig_get_powerstat(rig, &powerstat);

    if (retcode == RIG_OK)
    {
        STATE(rig)->powerstat = powerstat;
        rig_powerstat = powerstat;
    }

    return retcode;
}

static int rigctl_dispatch_ready(RIG *rig, const struct test_table *cmd_entry,
                                 unsigned char cmd, int preauth_command,
                                 int ext_resp, int *open_retcode)
{
    struct rig_state *rs = STATE(rig);

    *open_retcode = RIG_OK;

    if (!preauth_command && rs->comm_state == 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: %p rig not open...trying to reopen\n",
                  __func__, &rs->comm_state);
        *open_retcode = rig_open(rig);

        if (is_rigctld && *open_retcode == RIG_OK)
        {
            rigctl_refresh_powerstat(rig);
        }
    }

    if (is_rigctld && *open_retcode != RIG_OK)
    {
        return *open_retcode;
    }

    if (!preauth_command
            && (rs->powerstat == RIG_POWER_OFF
                || rs->powerstat == RIG_POWER_STANDBY)
            && (rig_powerstat == RIG_POWER_OFF
                || rig_powerstat == RIG_POWER_STANDBY)
            && cmd_entry->cmd != '1'
            && cmd_entry->cmd != '3'
            && cmd_entry->cmd != 0x8f
            && cmd_entry->cmd != 0xf0
            && cmd_entry->cmd != 0x87
            && cmd_entry->cmd != 0x88
            && cmd_entry->cmd != 0xa5
            && cmd_entry->cmd != 0xf2
            && cmd_entry->cmd != 0xfa
            && cmd_entry->cmd != 0xfb
            && rig->caps->rig_model != RIG_MODEL_POWERSDR)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: command %s not allowed when rig is powered off\n",
                  __func__, cmd_entry->name);
        return -RIG_EPOWER;
    }

    if (cmd >= 0xb0 && cmd <= 0xba && !is_rigctld)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: streaming command 0x%02x is available in rigctld only\n",
                  __func__, cmd);
        return -RIG_ENAVAIL;
    }

    if (cmd >= 0xb0 && cmd <= 0xba && !ext_resp)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: streaming command 0x%02x requires ext_resp (+)\n",
                  __func__, cmd);
        return request_failure(-RIG_EPROTO);
    }

    if (cmd > 0xb0 && cmd <= 0xba && !g_stream_registry.initialized)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: streaming command 0x%02x needs a stream registry\n",
                  __func__, cmd);
        return -RIG_ENAVAIL;
    }

    return RIG_OK;
}

#define CHECK_PREPARED_ARG(a) do { \
        if ((a) != 1) \
        { \
            rig_debug(RIG_DEBUG_ERR, "%s: invalid argument\n", __func__); \
            return -RIG_EINVAL; \
        } \
    } while (0)

static int rigctl_prepare_channel(RIG *rig, FILE *fin, FILE *fout,
                                  int interactive, int prompt, int ext_resp,
                                  const char *arg1, channel_t *chan)
{
    const channel_cap_t *mem_caps = NULL;
    const chan_t *chan_list;
    int status;
    char s[HAMLIB_MAXCHANDESC];

    memset(chan, 0, sizeof(*chan));

    if (isdigit((unsigned char)arg1[0]))
    {
        chan->vfo = RIG_VFO_MEM;
        CHECK_PREPARED_ARG(sscanf(arg1, "%d", &chan->channel_num));
        chan_list = rig_lookup_mem_caps(rig, chan->channel_num);

        if (chan_list)
        {
            mem_caps = &chan_list->mem_caps;
        }
    }
    else
    {
        chan->vfo = rig_parse_vfo(arg1);
        chan->channel_num = 0;
    }

    if (!mem_caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no memory channel capabilities for '%s'\n",
                  __func__, arg1);
        return request_failure(-RIG_ECONF);
    }

    if (mem_caps->bank_num)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "Bank Num: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->bank_num));
    }

    if (mem_caps->ant)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "ant: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->ant));
    }

    if (mem_caps->freq)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "Frequency: ");
        }

        CHECK_PREPARED_ARG(scan_protocol_freq(fin, &chan->freq));
    }

    if (mem_caps->mode)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "mode (FM,LSB,etc...): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%10s", s));
        chan->mode = rig_parse_mode(s);
    }

    if (mem_caps->width)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "width: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->width));
    }

    if (mem_caps->tx_freq)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "tx freq: ");
        }

        CHECK_PREPARED_ARG(scan_protocol_freq(fin, &chan->tx_freq));
    }

    if (mem_caps->tx_mode)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "tx mode (FM,LSB,etc...): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%10s", s));
        chan->tx_mode = rig_parse_mode(s);
    }

    if (mem_caps->tx_width)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "tx width: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->tx_width));
    }

    if (mem_caps->split)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "split (0,1): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &status));
        chan->split = status;
    }

    if (mem_caps->tx_vfo)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "tx vfo (VFOA,MEM,etc...): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%10s", s));
        chan->tx_vfo = rig_parse_vfo(s);
    }

    if (mem_caps->rptr_shift)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "rptr shift (+-0): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%12s", s));
        chan->rptr_shift = rig_parse_rptr_shift(s);
    }

    if (mem_caps->rptr_offs)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "rptr offset: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->rptr_offs));
    }

    if (mem_caps->tuning_step)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "tuning step: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->tuning_step));
    }

    if (mem_caps->rit)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "rit (Hz,0=off): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->rit));
    }

    if (mem_caps->xit)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "xit (Hz,0=off): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%ld", &chan->xit));
    }

    if (mem_caps->funcs)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "funcs: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%lx", &chan->funcs));
    }

    if (mem_caps->ctcss_tone)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout,
                          "ctcss tone freq in tenth of Hz (0=off): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->ctcss_tone));
    }

    if (mem_caps->ctcss_sql)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout,
                          "ctcss sql freq in tenth of Hz (0=off): ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->ctcss_sql));
    }

    if (mem_caps->dcs_code)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "dcs code: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->dcs_code));
    }

    if (mem_caps->dcs_sql)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "dcs sql: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->dcs_sql));
    }

    if (mem_caps->scan_group)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "scan group: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->scan_group));
    }

    if (mem_caps->flags)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "flags: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%d", &chan->flags));
    }

    if (mem_caps->channel_desc)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            fprintf_flush(fout, "channel desc: ");
        }

        CHECK_PREPARED_ARG(scanfc(fin, "%29s", s));
        strcpy(chan->channel_desc, s);
    }

    return RIG_OK;
}

/* Where the prompts for a command's trailing input go, and where the rest
 * of the reply goes (`*fout` is updated). rigctld buffers the reply until
 * the rig lock is released, but a client sends the input only once it has
 * seen the prompt: deliver what has been buffered so far, the extended
 * response header, and let the prompts go to the client as they are
 * written. Elsewhere the prompts go to the reply stream itself. */
static FILE *rigctl_prompt_stream(FILE **fout)
{
    struct handle_data *connection = rigctl_connection();

    if (connection == NULL || connection->reply == NULL)
    {
        return *fout;
    }

    rigctld_reply_flush(connection->reply);
    *fout = connection->reply->stream;
    return connection->reply->client;
}

static int rigctl_command_has_trailing_input(unsigned char cmd,
        const char *arg1)
{
    return cmd == 'H' || cmd == 0xb1
           || (cmd == 'V' && strcmp(arg1, "?") != 0
               && rig_parse_vfo(arg1) == RIG_VFO_NONE);
}

/* At the option limit only whitespace may follow. If the command already
 * failed, discard the remaining input without replacing its error. */
static int finish_stream_open_line(FILE *fin, int status)
{
    int c;

    while ((c = fgetc(fin)) != EOF && c != '\n' && c != '\r')
    {
        if (status == RIG_OK && !isspace((unsigned char)c))
        {
            status = -RIG_EINVAL;
        }
    }

    return ferror(fin) ? RIGCTL_PARSE_ERROR : status;
}

static int rigctl_prepare_command_input(RIG *rig, FILE *fin, FILE *fout,
                                        int interactive, int prompt,
                                        int ext_resp, unsigned char cmd,
                                        const char *arg1,
                                        union rigctl_command_input *prepared)
{
    if (cmd == 'V')
    {
        int c;

        while ((c = fgetc(fin)) != '\n' && c != '\r' && c > 0);

        return -RIG_EINVAL;
    }

    if (cmd == 'H')
    {
        return rigctl_prepare_channel(rig, fin, fout, interactive, prompt,
                                      ext_resp, arg1, &prepared->channel);
    }

    if (cmd == 0xb1 && interactive)
    {
        prepared->stream_open.count = hamlib_parse_kv_args(
                                          fin, prepared->stream_open.pairs,
                                          STREAM_OPEN_MAX_KV);

        if (ferror(fin))
        {
            return RIGCTL_PARSE_ERROR;
        }

        if (prepared->stream_open.count < 0)
        {
            return finish_stream_open_line(fin, -RIG_EINVAL);
        }

        if (prepared->stream_open.count == STREAM_OPEN_MAX_KV)
        {
            return finish_stream_open_line(fin, RIG_OK);
        }
    }

    return RIG_OK;
}

#undef CHECK_PREPARED_ARG

int rigctl_parse(RIG *my_rig, FILE *fin, FILE *fout, char *argv[], int argc,
                 sync_cb_t sync_cb,
                 int interactive, int prompt, int *vfo_opt, char send_cmd_term,
                 int *ext_resp_ptr, char *resp_sep_ptr, int use_password)
{
    int retcode = -RIG_EINTERNAL;        /* generic return code from functions */
    unsigned char cmd;
    struct test_table *cmd_entry = NULL;
    struct rig_state *rs = STATE(my_rig);
    struct handle_data *connection;

    char command[MAXARGSZ + 1] = "";
    char arg1[MAXARGSZ + 1], *p1 = NULL;
    char arg2[MAXARGSZ + 1], *p2 = NULL;
    char arg3[MAXARGSZ + 1], *p3 = NULL;
    vfo_t vfo = RIG_VFO_CURR;
    char client_version[32];
    char arg_format[8];
    int open_retcode = RIG_OK;
    int password_authenticated;
    int password_missing;
    int preauth_command;
    int sensitive_command;
    int lock_held = 0;
    union rigctl_command_input prepared = { 0 };

    rig_debug(RIG_DEBUG_TRACE, "%s: called, interactive=%d\n", __func__,
              interactive);

    SNPRINTF(arg_format, sizeof(arg_format), "%%%ds", MAXARGSZ - 1);

    /* cmd, internal, rigctld */
    if (!(interactive && prompt && have_rl))
    {

        if (interactive)
        {
            static int last_was_ret = 1;
            static int last_cmd;

            if (prompt)
            {
                fprintf_flush(fout, "\nRig command: ");
            }

            do
            {
                if ((retcode = scanfc(fin, "%c", &cmd)) < 1)
                {
                    if (last_cmd == 0)
                    {
                        rig_debug(RIG_DEBUG_WARN,
                                  "%s: nothing to scan#1? retcode=%d, last_cmd=[empty]\n",
                                  __func__,
                                  retcode);
                    }
                    else
                    {
                        rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#1? retcode=%d, last_cmd=%c\n",
                                  __func__,
                                  retcode, last_cmd);
                    }

                    return (RIGCTL_PARSE_ERROR);
                }

                if (cmd != 0xa && cmd != 0xd)
                {
                    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%c(%02x) handle=%d\n", __func__,
                              isprint(cmd) ? cmd : ' ', cmd, fileno(fin));
                }

                /* Extended response protocol requested with leading '+' on command
                 * string--rigctld only!
                 */
                if (cmd == '+' && !prompt)
                {
                    *ext_resp_ptr = 1;

                    if (scanfc(fin, "%c", &cmd) < 1)
                    {
                        rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#2?\n", __func__);
                        return (RIGCTL_PARSE_ERROR);
                    }
                }
                else if (cmd == '+' && prompt)
                {
                    return (RIG_OK);
                }

                if (cmd != '\\'
                        && cmd != '_'
                        && cmd != '#'
                        && cmd != '('
                        && cmd != ')'
                        && ispunct(cmd)
                        && !prompt)
                {

                    *ext_resp_ptr = 1;
                    *resp_sep_ptr = cmd;

                    if (scanfc(fin, "%c", &cmd) < 1)
                    {
                        rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#3?\n", __func__);
                        return (RIGCTL_PARSE_ERROR);
                    }
                }
                else if (cmd != '\\'
                         && cmd != '?'
                         && cmd != '_'
                         && cmd != '#'
                         && cmd != '('
                         && cmd != ')'
                         && ispunct(cmd)
                         && prompt)
                {

                    return (RIG_OK);
                }

                /* command by name */
                if (cmd == '\\')
                {
                    char cmd_name[MAXNAMSIZ + 1];

                    retcode = read_long_command_name(fin, cmd_name,
                                                     sizeof(cmd_name));

                    if (retcode != RIG_OK)
                    {
                        rig_debug(RIG_DEBUG_WARN,
                                  "%s: invalid long command name\n", __func__);

                        if (retcode != -RIG_EINVAL)
                        {
                            return (RIGCTL_PARSE_ERROR);
                        }

                        while ((retcode = fgetc(fin)) != EOF && retcode != '\n');

                        return (ferror(fin) ? RIGCTL_PARSE_ERROR : RIG_OK);
                    }

                    cmd = parse_arg(cmd_name);
                    rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd=%s handle=%d\n", __func__, cmd_name,
                              fileno(fin));
                    break;
                }

                //rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd==0x%02x\n", __func__, cmd);

                if (cmd == 0x0a || cmd == 0x0d)
                {
                    if (last_was_ret)
                    {
                        if (prompt)
                        {
                            fprintf(fout, "? for help, q to quit.\n");
                            fprintf_flush(fout, "\nRig command: ");
                        }

                        return (RIG_OK);
                    }

                    last_was_ret = 1;
                }
            }
            while (cmd == 0x0a || cmd == 0x0d);

            last_was_ret = 0;

            /* comment line */
            if (cmd == '#')
            {
                while (cmd != '\n' && cmd != '\r')
                {
                    if (scanfc(fin, "%c", &cmd) < 1)
                    {
                        rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#6?\n", __func__);
                        return (RIGCTL_PARSE_ERROR);
                    }
                }

                return (RIG_OK);
            }

            if (cmd == 'Q' || cmd == 'q')
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: quit returning NETRIGCTL_RET 0\n", __func__);

                if (interactive && !prompt) { fprintf(fout, "%s0\n", NETRIGCTL_RET); }

                fflush(fout);
                return (RIGCTL_PARSE_END);
            }

            if (cmd == '?')
            {
                usage_rig(fout);
                fflush(fout);
                return (RIG_OK);
            }
        }
        else
        {
            /* parse rest of command line */
            retcode = next_word(command, argc, argv, 1, fin, fout, 0);

            if (EOF == retcode)
            {
                return (RIGCTL_PARSE_END);
            }
            else if (retcode < 0)
            {
                return (RIGCTL_PARSE_ERROR);
            }
            else if ('\0' == command[1])
            {
                cmd = command[0];
            }
            else
            {
                cmd = parse_arg(command);
            }
        }

        if (strcmp(command, "skip-init") == 0)
        {
            // no-op now since it's automatic in non-interactive mode
            return (RIG_OK);
        }

        cmd_entry = find_cmd_entry(cmd);

        if (!cmd_entry)
        {
            if (cmd == 0)
            {
                fprintf(stderr, "Command '%s' not found!\n", command);
            }
            else if (cmd != ' ')
            {
                fprintf(stderr, "Command '%c' not found!\n", cmd);
            }

            return (RIG_OK);
        }

        sensitive_command = cmd_entry->flags & CMD_SENSITIVE;

        if (!(cmd_entry->flags & ARG_NOVFO) && *vfo_opt)
        {
            if (interactive)
            {
                arg1[0] = fgetc(fin);
                arg1[1] = 0;

                if (prompt && arg1[0] == 0x0a)
                {
                    fprintf_flush(fout, "VFO: ");
                }

                if (scanfc(fin, arg_format, arg1) < 1)
                {
                    rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#7?\n", __func__);
                    return (RIGCTL_PARSE_ERROR);
                }

                vfo = rig_parse_vfo(arg1);
            }
            else
            {
                retcode = next_word(arg1, argc, argv, 0, fin, fout,
                                    sensitive_command);

                if (EOF == retcode)
                {
                    fprintf(stderr, "Invalid arg for command '%s'\n",
                            cmd_entry->name);
                }
                else if (retcode < 0)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                vfo = rig_parse_vfo(arg1);
            }
        }

        if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug1\n", __func__); }

        if ((cmd_entry->flags & ARG_IN_LINE)
                && (cmd_entry->flags & ARG_IN1)
                && cmd_entry->arg1)
        {
            if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug2\n", __func__); }

            if (interactive)
            {
                char *nl;

                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug2a\n", __func__); }


                if (fgets(arg1, MAXARGSZ, fin) == NULL)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                if (arg1[0] == 0xa)
                {
                    if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug2b\n", __func__); }

                    if (prompt)
                    {
                        fprintf_flush(fout, "%s: ", cmd_entry->arg1);
                    }

                    if (fgets(arg1, MAXARGSZ, fin) == NULL)
                    {
                        return (RIGCTL_PARSE_ERROR);
                    }
                }

                nl = strchr(arg1, 0xa);

                if (nl)
                {
                    *nl = '\0';    /* chomp */
                }

                /* skip a space arg if first arg...happens parsing rigctld commands */
                {
                    p1 = arg1[0] == ' ' ? arg1 + 1 : arg1;
                }
            }
            else
            {
                retcode = next_word(arg1, argc, argv, 0, fin, fout,
                                    sensitive_command);

                if (EOF == retcode)
                {
                    fprintf(stderr, "Invalid arg for command '%s'\n",
                            cmd_entry->name);
                    return (RIGCTL_PARSE_END);
                }
                else if (retcode < 0)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                p1 = arg1;
            }
        }
        else if ((cmd_entry->flags & ARG_IN1) && cmd_entry->arg1)
        {
            if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug3\n", __func__); }

            if (interactive)
            {
                arg1[0] = fgetc(fin);
                arg1[1] = 0;

                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug4 arg1=%c\n", __func__, arg1[0]); }

                if (prompt && arg1[0] == 0x0a)
                {
                    fprintf_flush(fout, "%s: ", cmd_entry->arg1);
                }

                if (scanfc(fin, arg_format, arg1) < 1)
                {
                    rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#8?\n", __func__);
                    return (RIGCTL_PARSE_ERROR);
                }

                p1 = arg1;
            }
            else
            {
                retcode = next_word(arg1, argc, argv, 0, fin, fout,
                                    sensitive_command);

                if (EOF == retcode)
                {
                    fprintf(stderr, "Invalid arg for command '%s'\n",
                            cmd_entry->name);
                    return (1);
                }
                else if (retcode < 0)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                p1 = arg1;
            }
        }

        if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug5\n", __func__); }

        if (p1
                && p1[0] != '?'
                && (cmd_entry->flags & ARG_IN2)
                && cmd_entry->arg2)
        {
            if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug6\n", __func__); }

            if (interactive)
            {
                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug7\n", __func__); }

                arg2[0] = fgetc(fin);
                arg2[1] = 0;

                if (prompt && arg2[0]  == 0x0a)
                {
                    if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug8\n", __func__); }

                    fprintf_flush(fout, "%s: ", cmd_entry->arg2);
                }

                if (scanfc(fin, arg_format, arg2) < 1)
                {
                    rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#9?\n", __func__);
                    return (RIGCTL_PARSE_ERROR);
                }

                p2 = arg2;
            }
            else
            {
                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug9\n", __func__); }

                retcode = next_word(arg2, argc, argv, 0, fin, fout,
                                    sensitive_command);

                if (EOF == retcode)
                {
                    fprintf(stderr, "Invalid arg for command '%s'\n",
                            cmd_entry->name);
                    return (RIGCTL_PARSE_END);
                }
                else if (retcode < 0)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                p2 = arg2;
            }
        }

        if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug10\n", __func__); }

        if (p1
                && p1[0] != '?'
                && (cmd_entry->flags & ARG_IN3)
                && cmd_entry->arg3)
        {
            if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug11\n", __func__); }

            if (interactive)
            {
                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug12\n", __func__); }

                if (prompt)
                {
                    if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug13\n", __func__); }

                    fprintf_flush(fout, "%s: ", cmd_entry->arg3);
                }

                if (scanfc(fin, arg_format, arg3) < 1)
                {
                    rig_debug(RIG_DEBUG_WARN, "%s: nothing to scan#10?\n", __func__);
                    return (RIGCTL_PARSE_ERROR);
                }

                p3 = arg3;
            }
            else
            {
                if (debugflow) { rig_debug(RIG_DEBUG_TRACE, "%s: debug14\n", __func__); }

                retcode = next_word(arg3, argc, argv, 0, fin, fout,
                                    sensitive_command);

                if (EOF == retcode)
                {
                    fprintf(stderr,
                            "Invalid arg for command '%s'\n",
                            cmd_entry->name);
                    return (RIGCTL_PARSE_END);
                }
                else if (retcode < 0)
                {
                    return (RIGCTL_PARSE_ERROR);
                }

                p3 = arg3;
            }
        }
    }

#ifdef HAVE_LIBREADLINE

    if (interactive && prompt && have_rl)
    {
        int j, x;

#ifdef HAVE_READLINE_HISTORY
        /* Command name, " VFO" and up to three " arg" fields, plus the NUL. */
        rp_hist_buf = (char *)calloc(MAXNAMSIZ + 1 + MAXNAMSIZ
                                     + 3 * (1 + MAXARGSZ) + 1, sizeof(char));
#endif

        rp_getline("\nRig command: ");

        /* EOF (Ctl-D) received on empty input line, bail out gracefully. */
        if (!input_line)
        {
            fprintf_flush(fout, "\n");
            free(rp_hist_buf);
            return (RIGCTL_PARSE_END);
        }

        /* Q or q to quit */
        if (!(strncasecmp(input_line, "q", 1)))
        {
            free(rp_hist_buf);
            return (RIGCTL_PARSE_END);
        }

        /* '?' for help */
        if (!(strncmp(input_line, "?", 1)))
        {
            usage_rig(fout);
            fflush(fout);
            free(rp_hist_buf);
            return (RIG_OK);
        }

        /* '#' for comment */
        if (!(strncmp(input_line, "#", 1)))
        {
            free(rp_hist_buf);
            return (RIG_OK);
        }

        /* Blank line entered */
        if (!(strcmp(input_line, "")))
        {
            fprintf(fout, "? for help, q to quit.\n");
            fflush(fout);
            free(rp_hist_buf);
            return (RIG_OK);
        }

        rig_debug(RIG_DEBUG_TRACE, "%s: readline command received\n", __func__);

        /* Split input_line on any number of spaces to get the command token
         * Tabs are intercepted by readline for completion and a newline
         * causes readline to return the typed text.  If more than one
         * argument is given, it will be parsed out later.
         */
        result = strtok(input_line, " ");
readline_repeat:

        /* parsed_input stores pointers into input_line where the token strings
         * start.
         */
        if (result)
        {
            parsed_input[0] = result;
        }
        else
        {
            /* Oops!  Invoke GDB!! */
            fprintf_flush(fout, "\n");
            free(rp_hist_buf);
            return (RIGCTL_PARSE_END);
        }

        /* At this point parsed_input contains the typed text of the command
         * with surrounding space characters removed.  If Readline History is
         * available, copy the command string into a history buffer.
         */

        /* Single character command */
        if ((strlen(parsed_input[0]) == 1) && (*parsed_input[0] != '\\'))
        {
            cmd = *parsed_input[0];

#ifdef HAVE_READLINE_HISTORY

            /* Store what is typed, not validated, for history. */
            if (rp_hist_buf)
            {
                strncpy(rp_hist_buf, parsed_input[0], 1);
            }

#endif
        }
        /* Test the command token, parsed_input[0] */
        else if ((*parsed_input[0] == '\\') && (strlen(parsed_input[0]) > 1))
        {
            char cmd_name[MAXNAMSIZ];

            /* if there is no terminating '\0' character in the source string,
             * strncpy() doesn't add one even if the supplied length is less
             * than the destination array.  Truncate the source string here.
             */
            if (strlen(parsed_input[0] + 1) >= MAXNAMSIZ)
            {
                *(parsed_input[0] + MAXNAMSIZ) = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncpy(rp_hist_buf, parsed_input[0], MAXNAMSIZ);
            }

#endif
            /* The starting position of the source string is the first
             * character past the initial '\'.
             */
            SNPRINTF(cmd_name, sizeof(cmd_name), "%s", parsed_input[0] + 1);

            /* Sanity check as valid multiple character commands consist of
             * alphanumeric characters and the underscore ('_') character.
             */
            for (j = 0; cmd_name[j] != '\0'; j++)
            {
                if (!(isalnum((int)cmd_name[j]) || cmd_name[j] == '_'))
                {
                    fprintf(stderr,
                            "Valid multiple character command names contain alphanumeric characters plus '_'\n");
                    free(rp_hist_buf);
                    return (RIG_OK);
                }
            }

            cmd = parse_arg(cmd_name);
        }
        /* Single '\' entered, prompt again */
        else if ((*parsed_input[0] == '\\') && (strlen(parsed_input[0]) == 1))
        {
            free(rp_hist_buf);
            return (RIG_OK);
        }
        /* Multiple characters but no leading '\' */
        else
        {
            fprintf(stderr, "Precede multiple character command names with '\\'\n");
            free(rp_hist_buf);
            return (RIG_OK);
        }

        cmd_entry = find_cmd_entry(cmd);

        if (!cmd_entry)
        {
            if (cmd == '\0')
            {
                fprintf(stderr, "Command '%s' not found!\n", parsed_input[0]);
            }
            else
            {
                fprintf(stderr, "Command '%c' not found!\n", cmd);
            }

            free(rp_hist_buf);
            return (RIG_OK);
        }

#ifdef HAVE_READLINE_HISTORY

        if ((cmd_entry->flags & CMD_SENSITIVE) && rp_hist_buf)
        {
            free(rp_hist_buf);
            rp_hist_buf = NULL;
        }

#endif

        /* If vfo_opt is enabled (-o|--vfo) check if already given
         * or prompt for it.
         */
        if (!(cmd_entry->flags & ARG_NOVFO) && *vfo_opt)
        {
            /* Check if VFO was given with command. */
            result = strtok(NULL, " ");

            if (result)
            {
                x = 1;
                parsed_input[x] = result;
            }
            /* Need to prompt if a VFO string was not given. */
            else
            {
                x = 0;
                rp_getline("VFO: ");

                if (!input_line)
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }

                /* Blank line entered */
                if (!(strcmp(input_line, "")))
                {
                    fprintf(fout, "? for help, q to quit.\n");
                    fflush(fout);
                    free(rp_hist_buf);
                    return (RIG_OK);
                }

                /* Get the first token of input, the rest, if any, will be
                 * used later.
                 */
                result = strtok(input_line, " ");

                if (result)
                {
                    parsed_input[x] = result;
                }
                else
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }
            }

            /* VFO name tokens are presently quite short.  Truncate excessively
             * long strings.
             */
            if (strlen(parsed_input[x]) >= MAXNAMSIZ)
            {
                *(parsed_input[x] + (MAXNAMSIZ - 1)) = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncat(rp_hist_buf, " ", 2);
                strncat(rp_hist_buf, parsed_input[x], MAXNAMSIZ);
            }

#endif

            /* Sanity check, VFO names are alpha only. */
            for (j = 0; j < MAXNAMSIZ && parsed_input[x][j] != '\0'; j++)
            {
                if (!(isalpha((int)parsed_input[x][j])))
                {
                    parsed_input[x][j] = '\0';

                    break;
                }
            }

            vfo = rig_parse_vfo(parsed_input[x]);

            if (vfo == RIG_VFO_NONE)
            {
                fprintf(stderr,
                        "Warning:  VFO '%s' unrecognized, using 'currVFO' instead.\n",
                        parsed_input[x]);
                vfo = RIG_VFO_CURR;
            }
        }

        /* \send_cmd, \send_morse */
        if ((cmd_entry->flags & ARG_IN_LINE)
                && (cmd_entry->flags & ARG_IN1)
                && cmd_entry->arg1)
        {
            /* Check for a non-existent delimiter so as to not break up
             * remaining line into separate tokens (spaces OK).
             */
            result = strtok(NULL, "\0");

            if (*vfo_opt && result)
            {
                x = 2;
                parsed_input[x] = result;
            }
            else if (result)
            {
                x = 1;
                parsed_input[x] = result;
            }
            else
            {
                char pmptstr[(strlen(cmd_entry->arg1) + 3)];
                x = 0;

                strcpy(pmptstr, cmd_entry->arg1);
                strcat(pmptstr, ": ");

                rp_getline(pmptstr);

                /* Blank line entered */
                if (input_line && !(strcmp(input_line, "")))
                {
                    fprintf(fout, "? for help, q to quit.\n");
                    fflush(fout);
                    free(rp_hist_buf);
                    return (RIG_OK);
                }

                if (input_line)
                {
                    parsed_input[x] = input_line;
                }
                else
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }
            }

            /* The arg1 array size is MAXARGSZ + 1 so truncate it to fit if larger. */
            if (strlen(parsed_input[x]) > MAXARGSZ)
            {
                parsed_input[x][MAXARGSZ] = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncat(rp_hist_buf, " ", 2);
                strncat(rp_hist_buf, parsed_input[x], MAXARGSZ);
            }

#endif
            strcpy(arg1, parsed_input[x]);
            p1 = arg1;
        }

        /* Normal argument parsing. */
        else if ((cmd_entry->flags & ARG_IN1) && cmd_entry->arg1)
        {
            result = strtok(NULL, " ");

            if (*vfo_opt && result)
            {
                x = 2;
                parsed_input[x] = result;
            }
            else if (result)
            {
                x = 1;
                parsed_input[x] = result;
            }
            else
            {
                char pmptstr[(strlen(cmd_entry->arg1) + 3)];
                x = 0;

                strcpy(pmptstr, cmd_entry->arg1);
                strcat(pmptstr, ": ");

                rp_getline(pmptstr);

                if (!input_line || !(strcmp(input_line, "")))
                {
                    fprintf(fout, "? for help, q to quit.\n");
                    fflush(fout);
                    free(rp_hist_buf);
                    return (RIG_OK);
                }

                result = strtok(input_line, " ");

                if (result)
                {
                    parsed_input[x] = result;
                }
                else
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }
            }

            if (strlen(parsed_input[x]) > MAXARGSZ)
            {
                parsed_input[x][MAXARGSZ] = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncat(rp_hist_buf, " ", 2);
                strncat(rp_hist_buf, parsed_input[x], MAXARGSZ);
            }

#endif
            strcpy(arg1, parsed_input[x]);
            p1 = arg1;
        }

        if (p1
                && p1[0] != '?'
                && (cmd_entry->flags & ARG_IN2)
                && cmd_entry->arg2)
        {

            result = strtok(NULL, " ");

            if (*vfo_opt && result)
            {
                x = 3;
                parsed_input[x] = result;
            }
            else if (result)
            {
                x = 2;
                parsed_input[x] = result;
            }
            else
            {
                char pmptstr[(strlen(cmd_entry->arg2) + 3)];
                x = 0;

                strcpy(pmptstr, cmd_entry->arg2);
                strcat(pmptstr, ": ");

                rp_getline(pmptstr);

                if (!input_line || !(strcmp(input_line, "")))
                {
                    fprintf(fout, "? for help, q to quit.\n");
                    fflush(fout);
                    free(rp_hist_buf);
                    return (RIG_OK);
                }

                result = strtok(input_line, " ");

                if (result)
                {
                    parsed_input[x] = result;
                }
                else
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }
            }

            if (strlen(parsed_input[x]) > MAXARGSZ)
            {
                parsed_input[x][MAXARGSZ] = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncat(rp_hist_buf, " ", 2);
                strncat(rp_hist_buf, parsed_input[x], MAXARGSZ);
            }

#endif
            strcpy(arg2, parsed_input[x]);
            p2 = arg2;
        }

        if (p1
                && p1[0] != '?'
                && (cmd_entry->flags & ARG_IN3)
                && cmd_entry->arg3)
        {

            result = strtok(NULL, " ");

            if (*vfo_opt && result)
            {
                x = 4;
                parsed_input[x] = result;
            }
            else if (result)
            {
                x = 3;
                parsed_input[x] = result;
            }
            else
            {
                char pmptstr[(strlen(cmd_entry->arg3) + 3)];
                x = 0;

                strcpy(pmptstr, cmd_entry->arg3);
                strcat(pmptstr, ": ");

                rp_getline(pmptstr);

                if (!(strcmp(input_line, "")))
                {
                    fprintf(fout, "? for help, q to quit.\n");
                    fflush(fout);
                    free(rp_hist_buf);
                    return (RIG_OK);
                }

                result = strtok(input_line, " ");

                if (result)
                {
                    parsed_input[x] = result;
                }
                else
                {
                    fprintf_flush(fout, "\n");
                    free(rp_hist_buf);
                    return (RIGCTL_PARSE_END);
                }
            }

            if (strlen(parsed_input[x]) > MAXARGSZ)
            {
                parsed_input[x][MAXARGSZ] = '\0';
            }

#ifdef HAVE_READLINE_HISTORY

            if (rp_hist_buf)
            {
                strncat(rp_hist_buf, " ", 2);
                strncat(rp_hist_buf, parsed_input[x], MAXARGSZ);
            }

#endif
            strcpy(arg3, parsed_input[x]);
            p3 = arg3;
        }

#ifdef HAVE_READLINE_HISTORY

        if (rp_hist_buf)
        {
            add_history(rp_hist_buf);
            free(rp_hist_buf);
            rp_hist_buf = (char *)NULL;
        }

#endif
    }

#endif // HAVE_LIBREADLINE

    connection = rigctl_connection();

    if (connection)
    {
        connection->request_failed = 0;
    }

    password_authenticated = !use_password
                             || (connection && connection->is_passwordOK);
    preauth_command = use_password && (cmd_entry->flags & CMD_PREAUTH);
    sensitive_command = cmd_entry->flags & CMD_SENSITIVE;
    password_missing = use_password && !password_authenticated
                       && !preauth_command;

    /* Rejections can block on client output without using the rig. */
    if (sync_cb && !password_missing)
    {
        sync_cb(1);
        lock_held = 1;
    }

    if (!prompt)
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "rigctl(d): %c '%s' '%s' '%s' '%s'\n",
                  cmd,
                  rig_strvfo(vfo),
                  sensitive_command ? "<redacted>" : (p1 ? p1 : ""),
                  sensitive_command ? "<redacted>" : (p2 ? p2 : ""),
                  sensitive_command ? "<redacted>" : (p3 ? p3 : ""));
    }

    /*
     * Extended Response protocol: output received command name and arguments
     * response.  Don't send command header on '\chk_vfo' command.
     */
    if (p1) { strip_quotes(p1); }

    if (password_missing)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: password has not been provided\n", __func__);
    }

    if (interactive && *ext_resp_ptr && !prompt && cmd != 0xf0)
    {
        char a1[MAXARGSZ + 2];
        char a2[MAXARGSZ + 2];
        char a3[MAXARGSZ + 2];
        char vfo_str[MAXARGSZ + 2];

        *vfo_opt == 0 ? vfo_str[0] = '\0' : snprintf(vfo_str,
            sizeof(vfo_str),
            " %s",
            rig_strvfo(vfo));

        // exception for get_vfo_info cmd which fails with log4om otherwise
        if (sensitive_command)
        {
            a1[0] = '\0';
            a2[0] = '\0';
            a3[0] = '\0';
        }
        else if (*vfo_opt && cmd != 0xf3)
        {
            p1 == NULL ? a1[0] = '\0' : snprintf(a1, sizeof(a1), ":%s", p1);
        }
        else
        {
            p1 == NULL ? a1[0] = '\0' : snprintf(a1, sizeof(a1), " %s", p1);
        }

        if (!sensitive_command)
        {
            p2 == NULL ? a2[0] = '\0' : snprintf(a2, sizeof(a2), " %s", p2);
            p3 == NULL ? a3[0] = '\0' : snprintf(a3, sizeof(a3), " %s", p3);
        }

        if (cmd == 'b') { strtok(a1, "\r\n"); }

        fprintf(fout,
                "%s:%s%s%s%s%c",
                cmd_entry->name,
                vfo_str,
                a1,
                a2,
                a3,
                *resp_sep_ptr);
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: vfo_opt=%d\n", __func__, *vfo_opt);

    if (password_missing)
    {
        retcode = -RIG_ESECURITY;
    }
    else
    {
        retcode = rigctl_dispatch_ready(my_rig, cmd_entry, cmd,
                                        preauth_command, *ext_resp_ptr,
                                        &open_retcode);
    }

    if (retcode != RIG_OK && cmd == 0xb1 && interactive && !prompt)
    {
        if (lock_held)
        {
            sync_cb(0);
            lock_held = 0;
        }

        retcode = finish_stream_open_line(fin, retcode);
    }
    else if (password_missing)
    {
        fflush(fin);
    }
    else
    {
        if (retcode == RIG_OK
                && rigctl_command_has_trailing_input(cmd, p1))
        {
            int prepared_status;
            FILE *prompt_out;

            if (lock_held)
            {
                sync_cb(0);
                lock_held = 0;
            }

            prompt_out = rigctl_prompt_stream(&fout);
            prepared_status = rigctl_prepare_command_input(
                                  my_rig, fin, prompt_out, interactive, prompt,
                                  *ext_resp_ptr, cmd, p1, &prepared);

            if (sync_cb)
            {
                sync_cb(1);
                lock_held = 1;
            }

            /* A request rejected while the lock was released must not
             * reopen a rig another client closed meanwhile: a failed open
             * would be reported as the request's own failure. */
            if (prepared_status != RIG_OK)
            {
                retcode = prepared_status;
            }
            else
            {
                retcode = rigctl_dispatch_ready(my_rig, cmd_entry, cmd,
                                                preauth_command, *ext_resp_ptr,
                                                &open_retcode);
            }
        }

        if (retcode == RIG_OK)
        {
            if (password_authenticated)
            {
                rs->vfo_opt = *vfo_opt;
            }

            if (cmd_entry->flags & CMD_NO_RIG_LOCK)
            {
                memcpy(client_version, rs->client_version,
                       sizeof(client_version));

                if (lock_held)
                {
                    sync_cb(0);
                    lock_held = 0;
                }
            }

            retcode = (*cmd_entry->rig_routine)(my_rig,
                                                fout,
                                                &prepared,
                                                interactive,
                                                prompt,
                                                vfo_opt,
                                                send_cmd_term,
                                                *ext_resp_ptr,
                                                *resp_sep_ptr,
                                                cmd_entry,
                                                vfo,
                                                p1,
                                                p2 ? p2 : "",
                                                p3 ? p3 : "");
        }

        if (lock_held)
        {
            // we need to copy client_version to our thread in case there are multiple client versions
            // client_version is used to determine any backward compatibility requirements or problems
            memcpy(client_version, rs->client_version, sizeof(client_version));
        }
    }


    /* A completed stream close or drain must report its error to the client,
     * and so must a failure in the daemon's own stream setup. */
    if (retcode == -RIG_EIO && open_retcode == RIG_OK
            && cmd != 0xb2 && cmd != 0xb9
            && !(connection && connection->request_failed))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: RIG_EIO?\n", __func__);

        if (lock_held) { sync_cb(0); }

        return (retcode);
    }

    if (retcode != RIG_OK)
    {
        /* only for rigctld */
        if (interactive && !prompt)
        {
            rig_debug(RIG_DEBUG_TRACE, "%s: return#1 "NETRIGCTL_RET "%d\n", __func__,
                      retcode);
            fprintf(fout, NETRIGCTL_RET "%d\n", retcode);
            *ext_resp_ptr = 0;
            *resp_sep_ptr = '\n';

            /* The stream error is reported; do not reset the shared rig. */
            if (open_retcode == RIG_OK
                    && ((cmd == 0xb2 && retcode == -RIG_EIO)
                        || (cmd == 0xb9 && (retcode == -RIG_EIO
                                            || retcode == -RIG_ETIMEOUT))))
            {
                retcode = RIG_OK;
            }
        }
        else
        {
            fprintf(fout,
                    //"%s: error = %s\n",
                    //cmd_entry->name,
                    "error = %s\n",
                    rigerror(retcode));
        }
    }
    else
    {
        /* only for rigctld */
        if (interactive && !prompt)
        {
            /* netrigctl RIG_OK */
            if (!(cmd_entry->flags & ARG_OUT)
                    && !*ext_resp_ptr && cmd != 0xf0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: return#2 "NETRIGCTL_RET "0\n", __func__);
                fprintf(fout, NETRIGCTL_RET "0\n");
            }

            /* Extended Response protocol */
            else if (*ext_resp_ptr && cmd != 0xf0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: return#3 "NETRIGCTL_RET "0\n", __func__);
                fprintf(fout, NETRIGCTL_RET "0\n");
                *ext_resp_ptr = 0;
                *resp_sep_ptr = '\n';
            }
        }
    }

    if (*resp_sep_ptr != '\n') { fprintf(fout, "\n"); }

    fflush(fout);

#ifdef HAVE_LIBREADLINE

    if (input_line != NULL && (result = strtok(NULL, " "))) { goto readline_repeat; }

#endif

    if (lock_held) { sync_cb(0); }

    return (retcode);
}


declare_proto_rig(hamlib_version)
{
    fprintf(fout, "rigctl(d), %s\n\n", hamlib_version2);
    fprintf(fout, "%s\n", hamlib_copyright);
    return RIG_OK;
}

declare_proto_rig(client_version)
{
    struct rig_state *rs = STATE(rig);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", arg1, resp_sep);
    strncpy(rs->client_version, arg1, sizeof(rs->client_version) - 1);
    rig_debug(RIG_DEBUG_VERBOSE, "%s: client_version=%s\n", __func__,
              rs->client_version);
    return RIG_OK;
}


void usage_rig(FILE *fout)
{
    int column = 1;
    int wrapped = 0;

    fprintf(fout, "Commands (some may not be available for this rig):\n");

    for (int i = 0; test_list[i].cmd != 0; i++)
    {
        int nbspaces =
            20; // longest arguments are 32 chars: "TX Frequency,TX Mode,TX Passband"
        fprintf(fout,
                "%c: %-19s(", // longest commands are 19 chars, eg. "set_split_freq_mode"
                isprint(test_list[i].cmd) ? test_list[i].cmd : '?',
                test_list[i].name);


        if (test_list[i].arg1 && (test_list[i].flags & ARG_IN1))
        {
            nbspaces -= fprintf(fout, "%s", test_list[i].arg1);
        }

        if (test_list[i].arg2 && (test_list[i].flags & ARG_IN2))
        {
            nbspaces -= fprintf(fout, ",%s", test_list[i].arg2);
        }

        if (test_list[i].arg3 && (test_list[i].flags & ARG_IN3))
        {
            nbspaces -= fprintf(fout, ",%s", test_list[i].arg3);
        }

        if ((nbspaces < 1) || (column == 2) || wrapped)
        {
            fprintf(fout, ")\n");
            wrapped = (nbspaces < 1) && (column == 1);
            column = 1;
        }
        else
        {
            fprintf(fout, ")%*s", nbspaces, " ");
            column++;
        }
    }

    fprintf(fout,
            "\n\nIn interactive mode prefix long command names with '\\', e.g. '\\dump_state'\n\n"
            "The special command '-' is used to read further commands from standard input\n"
            "Commands and arguments read from standard input must be white space separated,\n"
            "comments are allowed, comments start with the # character and continue to the\n"
            "end of the line.\n");

    fprintf(fout, "\nError codes and messages\n");

    for (enum rig_errcode_e e = 0; e < RIG_EEND; ++e)
    {
        fprintf(fout, "-%d - %s", e, rigerror2(e));
    }

    fprintf(fout, "\nReport bugs to <hamlib-developer@lists.sourceforge.net>.\n");
}


int print_conf_list(const struct confparams *cfp, rig_ptr_t data)
{
    RIG *rig = (RIG *) data;
    char buf[128] = "";

    rig_get_conf2(rig, cfp->token, buf, sizeof(buf));
    printf("%s: \"%s\"\n" "\t" "Default: %s, Value: %s\n",
           cfp->name,
           cfp->tooltip,
           cfp->dflt,
           buf);

    switch (cfp->type)
    {
    case RIG_CONF_INT:
        printf("\tRange: %.0f..%.0f, step %.0f\n",
               cfp->u.n.min,
               cfp->u.n.max,
               cfp->u.n.step);
        break;

    case RIG_CONF_NUMERIC:
        printf("\tRange: %g..%g, step %.1f\n",
               cfp->u.n.min,
               cfp->u.n.max,
               cfp->u.n.step);
        break;

    case RIG_CONF_COMBO:
        if (!cfp->u.c.combostr[0])
        {
            break;
        }

        printf("\tCombo: %s", cfp->u.c.combostr[0]);

        for (int i = 1 ; i < RIG_COMBO_MAX && cfp->u.c.combostr[i]; i++)
        {
            printf(", %s", cfp->u.c.combostr[i]);
        }

        printf("\n");
        break;

    case RIG_CONF_STRING:
        printf("\tString.\n");
        break;

    case RIG_CONF_CHECKBUTTON:
        printf("\tCheck button.\n");
        break;

    case RIG_CONF_BUTTON:
        printf("\tButton.\n");
        break;

    default:
        printf("\tUnknown conf\n");
    }

    return 1;  /* !=0, we want them all ! */
}

// short list for rigctl/rigctld display
int print_conf_list2(const struct confparams *cfp, rig_ptr_t data)
{
    RIG *rig = (RIG *) data;
    char buf[128] = "";

    rig_get_conf2(rig, cfp->token, buf, sizeof(buf));
    fprintf(stdout, "%s: \"%s\"\n" "\t" "Default: %s, Value: %s\n",
            cfp->name,
            cfp->tooltip,
            cfp->dflt,
            buf);

    return 1;  /* !=0, we want them all ! */
}

static int hash_model_list(const struct rig_caps *caps, void *data)
{
    hash_add_model(caps->rig_model,
                   caps->mfg_name,
                   caps->model_name,
                   caps->version,
                   caps->macro_name,
                   rig_strstatus(caps->status));

    return 1;  /* !=0, we want them all ! */
}


static void print_model_list()
{
    struct mod_lst *s;

    for (s = models; s != NULL; s = (struct mod_lst *)(s->hh.next))
    {

        printf("%6d  %-23s%-24s%-16s%-12s%s\n",
               s->id,
               s->mfg_name,
               s->model_name,
               s->version,
               s->macro_name,
               s->status);

        if (strcmp(s->mfg_name, "Misc") == 0
                || strcmp(s->mfg_name, "Other") == 0
                || strcmp(s->mfg_name, "Dummy") == 0)
        {
            printf("Do not use %s as mfg_name\n", s->mfg_name);
            exit(0);
        }

        if (strcmp(s->model_name, "Misc") == 0
                || strcmp(s->model_name, "Other") == 0)
        {
            printf("Do not use %s as model_name\n", s->model_name);
            exit(0);
        }
    }
}


void list_models()
{
    int status;

    rig_load_all_backends();

    printf(" Rig #  Mfg                    Model                   Version         Status      Macro\n");
    status = rig_list_foreach(hash_model_list, NULL);

    if (status != RIG_OK)
    {
        fprintf(stderr, "rig_list_foreach: error = %s \n", rigerror2(status));
        exit(2);
    }

    hash_sort_by_model_id();
    print_model_list();
    hash_delete_all();
}

/*
 * static int (f)(RIG *rig, FILE *fout, int interactive, const struct test_table *cmd,
 *      vfo_t vfo, const void *arg1, const void *arg2, const void *arg3)
 */

/* 'F' */
declare_proto_rig(set_freq)
{
    freq_t freq;
    int retval;
#if 0 // implement set_freq VFO later if it can be detected
    char *fmt = "%"PRIll"%c";
#endif

    ENTERFUNC2;

    CHKSCN1ARG(parse_protocol_freq(arg1, &freq));
    retval = rig_set_freq(rig, vfo, freq);

    if (retval == RIG_OK)
    {
        //fprintf(fout, "%s%c", rig_strvfo(vfo), resp_sep);
        //fprintf(fout, fmt, (int64_t)freq, resp_sep);

    }

    RETURNFUNC2(retval);
}


/* 'f' */
declare_proto_rig(get_freq)
{
    int status;
    freq_t freq;
    // cppcheck-suppress *
    char *fmt = "%"PRIll"%c";

    ENTERFUNC2;

    status = rig_get_freq(rig, vfo, &freq);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);    /* i.e. "Frequency" */
    }

    fprintf(fout, fmt, (int64_t)freq, resp_sep);

#if 0 // this extra VFO being returned was confusing Log4OM

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);    /* i.e. "Frequency" */
    }

    fprintf(fout, "%s%c", rig_strvfo(vfo), resp_sep);
#endif

    RETURNFUNC2(status);
}


/* 'J' */
declare_proto_rig(set_rit)
{
    shortfreq_t rit;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%ld", &rit));

    RETURNFUNC2(rig_set_rit(rig, vfo, rit));
}


/* 'j' */
declare_proto_rig(get_rit)
{
    int status;
    shortfreq_t rit;

    ENTERFUNC2;

    status = rig_get_rit(rig, vfo, &rit);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%ld%c", rit, resp_sep);

    RETURNFUNC2(status);
}


/* 'Z' */
declare_proto_rig(set_xit)
{
    shortfreq_t xit;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%ld", &xit));

    RETURNFUNC2(rig_set_xit(rig, vfo, xit));
}


/* 'z' */
declare_proto_rig(get_xit)
{
    int status;
    shortfreq_t xit;

    ENTERFUNC2;

    status = rig_get_xit(rig, vfo, &xit);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%ld%c", xit, resp_sep);

    RETURNFUNC2(status);
}


/* 'M' */
declare_proto_rig(set_mode)
{
    rmode_t mode;
    pbwidth_t width;
    struct rig_state *rs = STATE(rig);

    ENTERFUNC2;

    if (rs->lock_mode || lock_mode) { RETURNFUNC2(RIG_OK); }

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_mode(s, sizeof(s), rs->mode_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    mode = rig_parse_mode(arg1);
    CHKSCN1ARG(sscanf(arg2, "%ld", &width));

    if (rs->lock_mode) { RETURNFUNC2(RIG_OK); }

    RETURNFUNC2(rig_set_mode(rig, vfo, mode, width));
}


/* 'm' */
declare_proto_rig(get_mode)
{
    int status;
    rmode_t mode;
    pbwidth_t width;

    ENTERFUNC2;

    status = rig_get_mode(rig, vfo, &mode, &width);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", rig_strrmode(mode), resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%ld%c", width, resp_sep);

    RETURNFUNC2(status);
}


/* 'V' */
declare_proto_rig(set_vfo)
{
    int retval;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_vfo(s, sizeof(s), STATE(rig)->vfo_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    vfo = rig_parse_vfo(arg1);

    if (vfo == RIG_VFO_NONE)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    retval = rig_set_vfo(rig, vfo);

#if 0 // see if we can make this dynamic

    if (retval == RIG_OK)
    {
        if ((interactive && prompt) || (interactive && !prompt && ext_resp))
        {
            // fprintf(fout, "%s: ", cmd->arg1);
        }

        fprintf(fout, "%s%c", rig_strvfo(vfo), resp_sep);
    }

#endif

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: set_vfo(%s) failed, requested %s\n", __func__,
                  rig_strvfo(vfo), arg1);
    }

    RETURNFUNC2(retval);
}


/* 'v' */
declare_proto_rig(get_vfo)
{
    int status;

    ENTERFUNC2;

    status = rig_get_vfo(rig, &vfo);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", rig_strvfo(vfo), resp_sep);

    RETURNFUNC2(status);
}

declare_proto_rig(get_rig_info)
{
    char buf[1024]; // big enough to last numerous years hopefully
    int ret;
    ENTERFUNC2;
    ret = rig_get_rig_info(rig, buf, sizeof(buf));

    if (ret != RIG_OK) { RETURNFUNC2(ret); }

    fprintf(fout, "%s\n", buf);
    RETURNFUNC2(RIG_OK);
}

/* '\get_vfo_info' */
declare_proto_rig(get_vfo_info)
{
    int retval;

    ENTERFUNC2;
    ELAPSED1;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_vfo(s, sizeof(s), STATE(rig)->vfo_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    vfo = rig_parse_vfo(arg1);
    freq_t freq = 0;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    split_t split;
    int satmode = 0;
    retval = rig_get_vfo_info(rig, vfo, &freq, &mode, &width, &split, &satmode);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: vfo=%s\n", __func__, rig_strvfo(vfo));
    }

    const char *modestr = rig_strrmode(mode);

    if (strlen(modestr) == 0) { modestr = "None"; }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: %.0f%c", cmd->arg2, freq, resp_sep);
        fprintf(fout, "%s: %s%c", cmd->arg3, modestr, resp_sep);
        fprintf(fout, "%s: %d%c", cmd->arg4, (int)width, resp_sep);
        fprintf(fout, "%s: %d%c", cmd->arg5, (int)split, resp_sep);
        fprintf(fout, "%s: %d%c", cmd->arg6, (int)satmode, resp_sep);
    }
    else
    {
        fprintf(fout, "%.0f%c%s%c%d%c%d%c%d\n", freq, resp_sep, modestr, resp_sep,
                (int)width, resp_sep, (int)split, resp_sep,
                (int)satmode);
    }

    ELAPSED2;
    RETURNFUNC2(retval);
}

/* '\get_vfo_list' */
declare_proto_rig(get_vfo_list)
{
    char prntbuf[256] = "";

    ENTERFUNC2;

    rig_sprintf_vfo(prntbuf, sizeof(prntbuf), STATE(rig)->vfo_list);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", prntbuf[0] ? prntbuf : "None", resp_sep);

    RETURNFUNC2(RIG_OK);
}

/* '\test' */
declare_proto_rig(test)
{
    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        fprintf(fout, "cw\n");
        RETURNFUNC2(RIG_OK);
    }

    if (strcmp(arg1, "cw") == 0) { rig_test_cw(rig); }

    RETURNFUNC2(RIG_OK);
}

struct mode_bandwidths
{
    pbwidth_t normal, narrow, wide;
};

static struct mode_bandwidths rigctl_mode_bandwidths(RIG *rig, rmode_t mode)
{
    const struct rig_state *state = STATE(rig);
    struct mode_bandwidths widths = { 0 };

    if (!(state->mode_list & mode)) { return widths; }

    widths.normal = rig_passband_normal(rig, mode);

    if (!widths.normal) { return widths; }

    if (mode == RIG_MODE_CWR || mode == RIG_MODE_RTTYR)
    {
        int has_reverse_filter = 0;

        for (int i = 0; i < HAMLIB_FLTLSTSIZ && state->filters[i].modes; i++)
        {
            const struct filter_list *filter = &state->filters[i];

            if (!(filter->modes & mode) || filter->width == RIG_FLT_ANY)
            {
                continue;
            }

            has_reverse_filter = 1;

            if (!widths.narrow && filter->width < widths.normal)
            {
                widths.narrow = filter->width;
            }
            else if (!widths.wide && filter->width > widths.normal)
            {
                widths.wide = filter->width;
            }
        }

        if (has_reverse_filter) { return widths; }

        mode = mode == RIG_MODE_CWR ? RIG_MODE_CW : RIG_MODE_RTTY;
    }

    widths.narrow = rig_passband_narrow(rig, mode);
    widths.wide = rig_passband_wide(rig, mode);
    return widths;
}

/* '\get_modes' */
declare_proto_rig(get_modes)
{
    char prntbuf[1024] = "";
    const char *column_sep = resp_sep == ',' ? "\t" : ",\t";

    ENTERFUNC2;

    rig_strrmodes(STATE(rig)->mode_list, prntbuf, sizeof(prntbuf));

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", prntbuf[0] ? prntbuf : "None", resp_sep);

    fprintf(fout, "Bandwidths:%c", resp_sep);

    for (rmode_t mode = 1; mode < RIG_MODE_TESTS_MAX; mode <<= 1)
    {
        struct mode_bandwidths widths = rigctl_mode_bandwidths(rig, mode);
        char normal[32], narrow[32], wide[32];

        if (widths.normal == 0)
        {
            continue;
        }

        if (resp_sep == ',')
        {
            if (format_protocol_freq(normal, sizeof(normal), widths.normal) != RIG_OK
                    || format_protocol_freq(narrow, sizeof(narrow), widths.narrow) != RIG_OK
                    || format_protocol_freq(wide, sizeof(wide), widths.wide) != RIG_OK)
            {
                RETURNFUNC2(-RIG_EINVAL);
            }
        }
        else
        {
            sprintf_freq(normal, sizeof(normal), widths.normal);
            sprintf_freq(narrow, sizeof(narrow), widths.narrow);
            sprintf_freq(wide, sizeof(wide), widths.wide);
        }

        fprintf(fout, "\t%s\tNormal: %s%sNarrow: %s%sWide: %s%c", rig_strrmode(mode),
                normal, column_sep, narrow, column_sep, wide, resp_sep);
    }

    RETURNFUNC2(RIG_OK);
}

declare_proto_rig(get_mode_bandwidths)
{
    rmode_t mode = rig_parse_mode(arg1);
    struct mode_bandwidths widths = rigctl_mode_bandwidths(rig, mode);

    ENTERFUNC2;

    if (widths.normal != 0)
    {
        fprintf(fout, "Mode=%s%c", rig_strrmode(mode), resp_sep);
        fprintf(fout, "Normal=%ldHz%c", widths.normal, resp_sep);
        fprintf(fout, "Narrow=%ldHz%c", widths.narrow, resp_sep);
        fprintf(fout, "Wide=%ldHz%c", widths.wide, resp_sep);
    }

    RETURNFUNC2(RIG_OK);
}




/* 'T' */
declare_proto_rig(set_ptt)
{
    int   scr;
    ptt_t ptt;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &scr));
    ptt = scr;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: set_ptt ptt=%d\n", __func__, ptt);

    /*
     * We allow RIG_PTT_ON_MIC and RIG_PTT_ON_DATA arriving from netrigctl.
     * However, if the rig does not have two separate CAT commands, or if
     * the rig is actually switched by a hardware signal (DTR etc.), then
     * we map this to RIG_PTT_ON.
     * Currently, this is not really necessary here because it is taken
     * case of in rig_set_ptt, but you never know ....
     */
    switch (ptt)
    {
    case RIG_PTT_ON_MIC:
    case RIG_PTT_ON_DATA:

        // No longer map this -- is confusing rigctld and MICDATA rigs
        // https://github.com/Hamlib/Hamlib/issues/998
#if 0

        // map to a legal value
        if (rig->caps->ptt_type != RIG_PTT_RIG_MICDATA)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: pttport.type.ptt=%d\n", __func__,
                      PTTPORT(rig)->type.ptt);
            ptt = RIG_PTT_ON;
        }

#endif

        break;

    case RIG_PTT_ON:
    case RIG_PTT_OFF:
        // nothing to do
        break;

    default:
        // this case is not handled in hamlib, but we guard against
        // illegal parameters here. The hamlib behaviour is to switch
        // on PTT whenever ptt != RIG_PTT_OFF.
        RETURNFUNC2(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_ERR, "%s: ptt=%d\n", __func__, ptt);
    RETURNFUNC2(rig_set_ptt(rig, vfo, ptt));
}


/* 't' */
declare_proto_rig(get_ptt)
{
    int status;
    ptt_t ptt = 0;

    ENTERFUNC2;

    status = rig_get_ptt(rig, vfo, &ptt);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    /* TODO MICDATA */
    fprintf(fout, "%d%c", ptt, resp_sep);

    RETURNFUNC2(status);
}


/* '0x8b' */
declare_proto_rig(get_dcd)
{
    int status;
    dcd_t dcd;

    ENTERFUNC2;

    status = rig_get_dcd(rig, vfo, &dcd);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", dcd, resp_sep);

    RETURNFUNC2(status);
}


/* 'R' */
declare_proto_rig(set_rptr_shift)
{
    rptr_shift_t rptr_shift;

    ENTERFUNC2;

    rptr_shift = rig_parse_rptr_shift(arg1);

    RETURNFUNC2(rig_set_rptr_shift(rig, vfo, rptr_shift));
}


/* 'r' */
declare_proto_rig(get_rptr_shift)
{
    int status;
    rptr_shift_t rptr_shift;

    ENTERFUNC2;

    status = rig_get_rptr_shift(rig, vfo, &rptr_shift);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", rig_strptrshift(rptr_shift), resp_sep);

    RETURNFUNC2(status);
}


/* 'O' */
declare_proto_rig(set_rptr_offs)
{
    unsigned long rptr_offs;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%lu", &rptr_offs));

    RETURNFUNC2(rig_set_rptr_offs(rig, vfo, rptr_offs));
}


/* 'o' */
declare_proto_rig(get_rptr_offs)
{
    int status;
    shortfreq_t rptr_offs;

    ENTERFUNC2;

    status = rig_get_rptr_offs(rig, vfo, &rptr_offs);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%ld%c", rptr_offs, resp_sep);

    RETURNFUNC2(status);
}


/* 'C' */
declare_proto_rig(set_ctcss_tone)
{
    tone_t tone;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%u", &tone));

    RETURNFUNC2(rig_set_ctcss_tone(rig, vfo, tone));
}


/* 'c' */
declare_proto_rig(get_ctcss_tone)
{
    int status;
    tone_t tone;

    ENTERFUNC2;

    status = rig_get_ctcss_tone(rig, vfo, &tone);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", tone, resp_sep);

    RETURNFUNC2(status);
}


/* 'D' */
declare_proto_rig(set_dcs_code)
{
    tone_t code;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%u", &code));

    RETURNFUNC2(rig_set_dcs_code(rig, vfo, code));
}


/* 'd' */
declare_proto_rig(get_dcs_code)
{
    int status;
    tone_t code;

    ENTERFUNC2;

    status = rig_get_dcs_code(rig, vfo, &code);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", code, resp_sep);

    RETURNFUNC2(status);
}


/* '0x90' */
declare_proto_rig(set_ctcss_sql)
{
    tone_t tone;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%u", &tone));

    RETURNFUNC2(rig_set_ctcss_sql(rig, vfo, tone));
}


/* '0x91' */
declare_proto_rig(get_ctcss_sql)
{
    int status;
    tone_t tone;

    ENTERFUNC2;

    status = rig_get_ctcss_sql(rig, vfo, &tone);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", tone, resp_sep);

    RETURNFUNC2(status);
}


/* '0x92' */
declare_proto_rig(set_dcs_sql)
{
    tone_t code;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%u", &code));

    RETURNFUNC2(rig_set_dcs_sql(rig, vfo, code));
}


/* '0x93' */
declare_proto_rig(get_dcs_sql)
{
    int status;
    tone_t code;

    ENTERFUNC2;

    status = rig_get_dcs_sql(rig, vfo, &code);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", code, resp_sep);

    RETURNFUNC2(status);
}


/* 'I' */
declare_proto_rig(set_split_freq)
{
    freq_t txfreq;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    CHKSCN1ARG(parse_protocol_freq(arg1, &txfreq));

    RETURNFUNC2(rig_set_split_freq(rig, txvfo, txfreq));
}


/* 'i' */
declare_proto_rig(get_split_freq)
{
    int status;
    freq_t txfreq;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    status = rig_get_split_freq(rig, txvfo, &txfreq);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%"PRIll"%c", (int64_t)txfreq, resp_sep);

    RETURNFUNC2(status);
}


/* 'X' */
declare_proto_rig(set_split_mode)
{
    rmode_t mode;
    int  width;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_mode(s, sizeof(s), STATE(rig)->mode_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    // mode could be RIG_MODE_NONE here
    // we treat it as non-fatal
    // rig_parse_mode will spit out error msg
    mode = rig_parse_mode(arg1);
    CHKSCN1ARG(sscanf(arg2, "%d", &width));
    RETURNFUNC2(rig_set_split_mode(rig, txvfo, mode, (pbwidth_t) width));
}


/* 'x' */
declare_proto_rig(get_split_mode)
{
    int status;
    rmode_t mode;
    pbwidth_t width;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    status = rig_get_split_mode(rig, txvfo, &mode, &width);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", rig_strrmode(mode), resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%ld%c", width, resp_sep);

    RETURNFUNC2(status);
}


/* 'K' */
declare_proto_rig(set_split_freq_mode)
{
    freq_t freq;
    rmode_t mode;
    int  width;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_mode(s, sizeof(s), STATE(rig)->mode_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    CHKSCN1ARG(parse_protocol_freq(arg1, &freq));
    mode = rig_parse_mode(arg2);
    CHKSCN1ARG(sscanf(arg3, "%d", &width));
    RETURNFUNC2(rig_set_split_freq_mode(rig, txvfo, freq, mode, (pbwidth_t) width));
}


/* 'k' */
declare_proto_rig(get_split_freq_mode)
{
    int status;
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    vfo_t txvfo = RIG_VFO_TX;

    ENTERFUNC2;

    status = rig_get_split_freq_mode(rig, txvfo, &freq, &mode, &width);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%"PRIll"%c", (int64_t)freq, resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%s%c", rig_strrmode(mode), resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg3);
    }

    fprintf(fout, "%ld%c", width, resp_sep);

    RETURNFUNC2(status);
}


/* 'S' */
declare_proto_rig(set_split_vfo)
{
    int split;
    vfo_t tx_vfo;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &split));

    if (!strcmp(arg2, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_vfo(s, sizeof(s), STATE(rig)->vfo_list);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    tx_vfo = rig_parse_vfo(arg2);

    if (tx_vfo == RIG_VFO_NONE)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): rx_vfo = %s, tx_vfo = %s\n", __func__,
              __LINE__, rig_strvfo(vfo), rig_strvfo(tx_vfo));

    RETURNFUNC2(rig_set_split_vfo(rig, vfo, (split_t) split, tx_vfo));
}


/* 's' */
declare_proto_rig(get_split_vfo)
{
    int status;
    split_t split;
    vfo_t tx_vfo;

    ENTERFUNC2;

    status = rig_get_split_vfo(rig, vfo, &split, &tx_vfo);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", split, resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%s%c", rig_strvfo(tx_vfo), resp_sep);

    RETURNFUNC2(status);
}


/* 'N' */
declare_proto_rig(set_ts)
{
    unsigned long ts;
    char s[SPRINTF_MAX_SIZE];

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        rig_sprintf_tuning_steps(s, sizeof(s), rig->caps->tuning_steps);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    CHKSCN1ARG(sscanf(arg1, "%lu", &ts));

    RETURNFUNC2(rig_set_ts(rig, vfo, ts));
}


/* 'n' */
declare_proto_rig(get_ts)
{
    int status;
    shortfreq_t ts;

    ENTERFUNC2;

    status = rig_get_ts(rig, vfo, &ts);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%ld%c", ts, resp_sep);

    RETURNFUNC2(status);
}


/* '2' */
declare_proto_rig(power2mW)
{
    int status;
    float power;
    freq_t freq;
    rmode_t mode;
    unsigned int mwp;

    ENTERFUNC2;

    CHKSCN1ARG(rigctl_parse_float(arg1, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                  &power) == RIG_OK);
    CHKSCN1ARG(parse_protocol_freq(arg2, &freq));
    mode = rig_parse_mode(arg3);

    status = rig_power2mW(rig, &mwp, power, freq, mode);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg4);
    }

    fprintf(fout, "%i%c", mwp, resp_sep);

    RETURNFUNC2(status);
}


/* '4' */
declare_proto_rig(mW2power)
{
    int status;
    float power;
    freq_t freq;
    rmode_t mode;
    unsigned int mwp;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%u", &mwp));
    CHKSCN1ARG(parse_protocol_freq(arg2, &freq));
    mode = rig_parse_mode(arg3);

    status = rig_mW2power(rig, &power, mwp, freq, mode);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg4);
    }

    PRINT_PROTOCOL_DECIMAL("%f", power);
    fputc(resp_sep, fout);

    RETURNFUNC2(status);
}


/*
 * RIG_CONF_ extparm's type:
 *   NUMERIC: val.f
 *   COMBO: val.i, starting from 0
 *   STRING: val.s
 *   CHECKBUTTON: val.i 0/1
 *
 * 'L'
 */
declare_proto_rig(set_level)
{
    setting_t level;
    value_t val;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_level(s, sizeof(s), STATE(rig)->has_set_level);
        fputs(s, fout);

        if (rig->caps->set_ext_level)
        {
            sprintf_level_ext(s, sizeof(s), rig->caps->extlevels);
            fputs(s, fout);
        }

        fputc('\n', fout);
        RETURNFUNC2(RIG_OK);
    }

    level = rig_parse_level(arg1);

    if (!strcmp(arg2, "?"))
    {
        if (level == RIG_LEVEL_METER)
        {
            fprintf(fout, "COMP ALC SWR ID/IC VDD DB PO TEMP%c", resp_sep);
        }
        else
        {
            const gran_t *gran = STATE(rig)->level_gran;
            int idx = rig_setting2idx(level);

            if (RIG_LEVEL_IS_FLOAT(level))
            {
                fputc('(', fout);
                PRINT_PROTOCOL_DECIMAL("%f", gran[idx].min.f);
                fputs("..", fout);
                PRINT_PROTOCOL_DECIMAL("%f", gran[idx].max.f);
                fputc('/', fout);
                PRINT_PROTOCOL_DECIMAL("%f", gran[idx].step.f);
                fputc(')', fout);
                fputc(resp_sep, fout);
            }
            else
            {
                fprintf(fout, "(%d..%d/%d)%c", gran[idx].min.i,
                        gran[idx].max.i, gran[idx].step.i, resp_sep);
            }
        }

        RETURNFUNC2(RIG_OK);
    }


    if (!rig_has_set_level(rig, level))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_ENAVAIL);    /* no such parameter */
        }


        switch (cfp->type)
        {
        case RIG_CONF_BUTTON:
            /* arg is ignored */
            val.i = 0; // avoid passing uninitialized data
            break;

        case RIG_CONF_CHECKBUTTON:
        case RIG_CONF_COMBO:
            CHKSCN1ARG(sscanf(arg2, "%d", &val.i));
            break;

        case RIG_CONF_INT:
            CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                          &val.f) == RIG_OK);
            break;

        case RIG_CONF_NUMERIC:
            CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                          &val.f) == RIG_OK);
            break;

        case RIG_CONF_STRING:
            val.cs = arg2;
            break;

        default:
            RETURNFUNC2(request_failure(-RIG_ECONF));
        }

        RETURNFUNC2(rig_set_ext_level(rig, vfo, cfp->token, val));
    }

    int dummy;

    if (level == RIG_LEVEL_METER && sscanf(arg2, "%d", &dummy) <= 0)
    {
        if (strcmp(arg2, "COMP") == 0) { arg2 = "2"; }
        else if (strcmp(arg2, "ALC") == 0) { arg2 = "4"; }
        else if (strcmp(arg2, "SWR") == 0) { arg2 = "1"; }
        else if (strcmp(arg2, "ID") == 0 || strcmp(arg2, "IC") == 0) { arg2 = "8"; }
        else if (strcmp(arg2, "VDD") == 0) { arg2 = "64"; }
        else if (strcmp(arg2, "DB") == 0) { arg2 = "16"; }
        else if (strcmp(arg2, "PO") == 0) { arg2 = "32"; }
        else if (strcmp(arg2, "TEMP") == 0) { arg2 = "128"; }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: unknown meter=%s, only know COMP,ALC,SWR,ID/IC,VDD,DB,PO,TEMP\n", __func__,
                      arg2);
            RETURNFUNC2(-RIG_EINVAL);
        }
    }

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                      &val.f) == RIG_OK);
    }
    else
    {
        CHKSCN1ARG(sscanf(arg2, "%d", &val.i));
    }

    RETURNFUNC2(rig_set_level(rig, vfo, level, val));
}


/* 'l' */
declare_proto_rig(get_level)
{
    int status;
    setting_t level;
    value_t val;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_level(s, sizeof(s), STATE(rig)->has_get_level);
        fputs(s, fout);

        if (rig->caps->get_ext_level)
        {
            sprintf_level_ext(s, sizeof(s), rig->caps->extlevels);
            fprintf(fout, "%s%c", s, resp_sep);
        }

        fputc('\n', fout);
        RETURNFUNC2(RIG_OK);
    }

    level = rig_parse_level(arg1);

    if (!rig_has_get_level(rig, level))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: level not found=%s\n", __func__, arg1);
            RETURNFUNC2(-RIG_EINVAL);    /* no such parameter */
        }

        status = rig_get_ext_level(rig, vfo, cfp->token, &val);

        if (status != RIG_OK)
        {
            RETURNFUNC2(status);
        }

        if (interactive && prompt)
        {
            fprintf(fout, "%s: ", cmd->arg2);
        }

        switch (cfp->type)
        {
        case RIG_CONF_BUTTON:
            /* there's no sense in retrieving value of stateless button */
            RETURNFUNC2(-RIG_EINVAL);

        case RIG_CONF_CHECKBUTTON:
        case RIG_CONF_COMBO:
            fprintf(fout, "%d%c", val.i, resp_sep);
            break;

        case RIG_CONF_NUMERIC:
            PRINT_PROTOCOL_DECIMAL("%g", val.f);
            fputc(resp_sep, fout);
            break;

        case RIG_CONF_INT:
            PRINT_PROTOCOL_DECIMAL("%.0f", val.f);
            fputc(resp_sep, fout);
            break;

        case RIG_CONF_STRING:
            fprintf(fout, "%s%c", val.s, resp_sep);
            break;

        default:
            RETURNFUNC2(request_failure(-RIG_ECONF));
        }

        RETURNFUNC2(status);
    }

    status = rig_get_level(rig, vfo, level, &val);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if (interactive && prompt)
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    if (level == RIG_LEVEL_METER && interactive && prompt)
    {
        // we will show text answers as they make morse sense for rigtl
        switch (val.i)
        {
        case RIG_METER_COMP: fprintf(fout, "%d=%s%c", val.i, "COMP", resp_sep); break;

        case RIG_METER_ALC: fprintf(fout, "%d=%s%c", val.i, "ALC", resp_sep); break;

        case RIG_METER_SWR: fprintf(fout, "%d=%s%c", val.i, "SWR", resp_sep); break;

        case RIG_METER_IC: fprintf(fout, "%d=%s%c", val.i, "IC", resp_sep); break;

        case RIG_METER_VDD: fprintf(fout, "%d=%s%c", val.i, "VDD", resp_sep); break;

        case RIG_METER_DB: fprintf(fout, "%d=%s%c", val.i, "DB", resp_sep); break;

        case RIG_METER_PO: fprintf(fout, "%d=%s%c", val.i, "PO", resp_sep); break;

        case RIG_METER_TEMP: fprintf(fout, "%d=%s%c", val.i, "TEMP", resp_sep); break;

        default:
            rig_debug(RIG_DEBUG_ERR,
                      "%s: unknown meter=%d, only know COMP,ALC,SWR,ID/IC,VDD,DB,PO,TEMP\n", __func__,
                      val.i);
            RETURNFUNC2(-RIG_EINVAL);
        }

        RETURNFUNC2(RIG_OK);
    }


    if (RIG_LEVEL_IS_FLOAT(level))
    {
        PRINT_PROTOCOL_DECIMAL("%g", val.f);
        fputc(resp_sep, fout);
    }
    else
    {
        fprintf(fout, "%d%c", val.i, resp_sep);
    }

    RETURNFUNC2(status);
}


/* 'U' */
declare_proto_rig(set_func)
{
    setting_t func;
    int func_stat;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_func(s, sizeof(s), STATE(rig)->has_set_func);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    func = rig_parse_func(arg1);

    if (!rig_has_set_func(rig, func))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_ENAVAIL);    /* no such parameter */
        }

        CHKSCN1ARG(sscanf(arg2, "%d", &func_stat));

        RETURNFUNC2(rig_set_ext_func(rig, vfo, cfp->token, func_stat));
    }

    CHKSCN1ARG(sscanf(arg2, "%d", &func_stat));
    RETURNFUNC2(rig_set_func(rig, vfo, func, func_stat));
}


/* 'u' */
declare_proto_rig(get_func)
{
    int status;
    setting_t func;
    int func_stat;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_func(s, sizeof(s), STATE(rig)->has_get_func);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    func = rig_parse_func(arg1);

    if (!rig_has_get_func(rig, func))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_EINVAL);    /* no such parameter */
        }

        status = rig_get_ext_func(rig, vfo, cfp->token, &func_stat);

        if (status != RIG_OK)
        {
            RETURNFUNC2(status);
        }

        if (interactive && prompt)
        {
            fprintf(fout, "%s: ", cmd->arg2);
        }

        fprintf(fout, "%d%c", func_stat, resp_sep);

        RETURNFUNC2(status);
    }

    status = rig_get_func(rig, vfo, func, &func_stat);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if (interactive && prompt)
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", func_stat, resp_sep);

    RETURNFUNC2(status);
}


/* 'P' */
declare_proto_rig(set_parm)
{
    setting_t parm;
    value_t val;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_parm(s, sizeof(s), STATE(rig)->has_set_parm);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    parm = rig_parse_parm(arg1);

    if ((parm == RIG_PARM_BANDSELECT || parm == RIG_PARM_KEYERTYPE)
            && !strcmp(arg2, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_parm_gran(s, sizeof(s) - 1, parm, rig->caps->parm_gran);
        char *p = strchr(s, ')');

        if (p) { *p = 0; }

        p = strchr(s, '(');

        if (p)
        {
            char *comma;

            while ((comma = strchr(p, ','))) { *comma = ' '; }

            fprintf(fout, "%s\n", p + 1);
            RETURNFUNC2(RIG_OK);
        }
        else { RETURNFUNC2(request_failure(-RIG_EINTERNAL)); }
    }

    if (parm == RIG_PARM_KEYERTYPE && strcmp(arg2, "?") != 0)
    {
        if (strcmp(arg2, "STRAIGHT") == 0) {arg2 = "0";}
        else if (strcmp(arg2, "BUG") == 0) {arg2 = "1";}
        else if (strcmp(arg2, "PADDLE") == 0) {arg2 = "2";}
        else {RETURNFUNC2(-RIG_EINVAL)}
    }

    if (!rig_has_set_parm(rig, parm))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_EINVAL);    /* no such parameter */
        }

        switch (cfp->type)
        {
        case RIG_CONF_BUTTON:
            /* arg is ignored */
            val.i = 0; // avoid passing uninitialized data
            break;

        case RIG_CONF_CHECKBUTTON:
        case RIG_CONF_COMBO:
            CHKSCN1ARG(sscanf(arg2, "%d", &val.i));
            break;

        case RIG_CONF_INT:
            CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                          &val.f) == RIG_OK);
            break;

        case RIG_CONF_NUMERIC:
            CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                          &val.f) == RIG_OK);
            break;

        case RIG_CONF_STRING:
#if 0
            if (parm == RIG_PARM_KEYERTYPE)
            {
                val.i = atoi(arg2);
            }
            else
#endif
            {
                val.cs = arg2;
            }

            break;

        case RIG_CONF_BINARY:
            val.b.d = (unsigned char *)arg2;
            break;

        default:
            RETURNFUNC2(request_failure(-RIG_ECONF));
        }

        RETURNFUNC2(rig_set_ext_parm(rig, cfp->token, val));
    }

    if (RIG_PARM_IS_FLOAT(parm))
    {
        CHKSCN1ARG(rigctl_parse_float(arg2, RIGCTL_DECIMAL_DOT_OR_COMMA,
                                      &val.f) == RIG_OK);
    }
    else if (RIG_PARM_IS_STRING(parm))
    {
#if 0

        if (parm == RIG_PARM_KEYERTYPE)
        {
            val.i = atoi(arg2);
        }
        else
#endif
        {
            val.cs = arg2;
        }
    }
    else
    {
        CHKSCN1ARG(sscanf(arg2, "%d", &val.i));
    }

    RETURNFUNC2(rig_set_parm(rig, parm, val));
}


/* 'p' */
declare_proto_rig(get_parm)
{
    int status;
    setting_t parm;
    value_t val;
    char buffer[RIG_BIN_MAX];

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_parm(s, sizeof(s), STATE(rig)->has_get_parm);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    parm = rig_parse_parm(arg1);

    if (!rig_has_get_parm(rig, parm))
    {
        const struct confparams *cfp;

        cfp = rig_ext_lookup(rig, arg1);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_EINVAL);    /* no such parameter */
        }

        switch (cfp->type)
        {
        case RIG_CONF_STRING:
            memset(buffer, '0', sizeof(buffer));
            buffer[sizeof(buffer) - 1] = 0;
            val.s = buffer;
            break;

        case RIG_CONF_BINARY:
            memset(buffer, 0, sizeof(buffer));
            val.b.d = (unsigned char *)buffer;
            val.b.l = RIG_BIN_MAX;
            break;

        default:
            break;
        }

        status = rig_get_ext_parm(rig, cfp->token, &val);

        if (status != RIG_OK)
        {
            RETURNFUNC2(status);
        }

        if (interactive && prompt)
        {
            fprintf(fout, "%s: ", cmd->arg2);
        }

        switch (cfp->type)
        {
        case RIG_CONF_BUTTON:
            /* there's not sense in retrieving value of stateless button */
            RETURNFUNC2(-RIG_EINVAL);

        case RIG_CONF_CHECKBUTTON:
        case RIG_CONF_COMBO:
            fprintf(fout, "%d%c", val.i, resp_sep);
            break;

        case RIG_CONF_INT:
            PRINT_PROTOCOL_DECIMAL("%.0f", val.f);
            fputc(resp_sep, fout);
            break;

        case RIG_CONF_NUMERIC:
            PRINT_PROTOCOL_DECIMAL("%g", val.f);
            fputc(resp_sep, fout);
            break;

        case RIG_CONF_STRING:
            fprintf(fout, "%s%c", val.s, resp_sep);
            break;

        case RIG_CONF_BINARY:
            dump_hex((unsigned char *)buffer, val.b.l);
            fprintf(fout, "%c", resp_sep);
            break;

        default:
            RETURNFUNC2(request_failure(-RIG_ECONF));
        }

        RETURNFUNC2(status);
    }

    status = rig_get_parm(rig, parm, &val);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if (interactive && prompt)
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    if (parm == RIG_PARM_KEYERTYPE)
    {
        const char *cs;

        if (val.cs == NULL) {cs = "(null)";}
        else if (strcmp(val.cs, "0") == 0) {cs = "STRAIGHT";}
        else if (strcmp(val.cs, "1") == 0) {cs = "BUG";}
        else if (strcmp(val.cs, "2") == 0) {cs = "PADDLE";}
        else {cs = "UNKNOWN";}

        fprintf(fout, "%s%c", cs, resp_sep);
    }
    else if (RIG_PARM_IS_FLOAT(parm))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: float\n", __func__);
        PRINT_PROTOCOL_DECIMAL("%f", val.f);
        fputc(resp_sep, fout);
    }
    else if (RIG_PARM_IS_STRING(parm))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: string\n", __func__);
        fprintf(fout, "%s%c", val.s, resp_sep);
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: int\n", __func__);
        fprintf(fout, "%d%c", val.i, resp_sep);
    }

    RETURNFUNC2(status);
}


/* 'B' */
declare_proto_rig(set_bank)
{
    int bank;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &bank));

    RETURNFUNC2(rig_set_bank(rig, vfo, bank));
}


/* 'E' */
declare_proto_rig(set_mem)
{
    int ch;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &ch));

    RETURNFUNC2(rig_set_mem(rig, vfo, ch));
}


/* 'e' */
declare_proto_rig(get_mem)
{
    int status;
    int ch;

    ENTERFUNC2;

    status = rig_get_mem(rig, vfo, &ch);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", ch, resp_sep);

    RETURNFUNC2(status);
}


/* 'G' */
declare_proto_rig(vfo_op)
{
    vfo_op_t op;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_vfop(s, sizeof(s), STATE(rig)->vfo_ops);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    op = rig_parse_vfo_op(arg1);

    if (RIG_OP_NONE == op)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig_parse_vfo failed with '%s'\n", __func__,
                  arg1);
        RETURNFUNC2(-RIG_EINVAL);
    }

    RETURNFUNC2(rig_vfo_op(rig, vfo, op));
}


/* 'g' */
declare_proto_rig(scan)
{
    scan_t op;
    int ch;

    ENTERFUNC2;

    if (!strcmp(arg1, "?"))
    {
        char s[SPRINTF_MAX_SIZE];
        rig_sprintf_scan(s, sizeof(s), rig->caps->scan_ops);
        fprintf(fout, "%s\n", s);
        RETURNFUNC2(RIG_OK);
    }

    op = rig_parse_scan(arg1);
    CHKSCN1ARG(sscanf(arg2, "%d", &ch));
    RETURNFUNC2(rig_scan(rig, vfo, op, ch));
}


/* 'H' */
declare_proto_rig(set_channel)
{
    ENTERFUNC2;
    RETURNFUNC2(rig_set_channel(rig, vfo, &prepared->channel));
}
/* 'h' */
declare_proto_rig(get_channel)
{
    int status;
    int read_only = 0;
    channel_t chan;

    ENTERFUNC2;

    memset(&chan, 0, sizeof(channel_t));

    if (isdigit((int)arg1[0]))
    {
        chan.vfo = RIG_VFO_MEM;
        CHKSCN1ARG(sscanf(arg1, "%d", &chan.channel_num));
    }
    else
    {
        chan.vfo = rig_parse_vfo(arg1);
        chan.channel_num = 0;
    }

    CHKSCN1ARG(sscanf(arg2, "%d", &read_only));

    status = rig_get_channel(rig, RIG_VFO_NONE, &chan, read_only);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    status = dump_chan(fout, rig, &chan);

    if (chan.ext_levels)
    {
        free(chan.ext_levels);
    }

    RETURNFUNC2(status);
}


/* 'A' */
/**
 * \deprecated Function deprecated. Use the new async data functionality instead.
 */
declare_proto_rig(set_trn)
{
    ENTERFUNC2;
    RETURNFUNC2(-RIG_EDEPRECATED);
}


/* 'a' */
/**
 * \deprecated Function deprecated. Use the new async data functionality instead.
 */
declare_proto_rig(get_trn)
{
    ENTERFUNC2;
    RETURNFUNC2(-RIG_EDEPRECATED);
}


/* '_' */
declare_proto_rig(get_info)
{
    const char *s;

    ENTERFUNC2;

    s = rig_get_info(rig);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s%c", s ? s : "None", resp_sep);

    RETURNFUNC2(RIG_OK);
}


int dump_chan(FILE *fout, RIG *rig, channel_t *chan)
{
    int idx, firstloop = 1;
    char freqbuf[32];
    char widthbuf[32];
    char prntbuf[256];

    ENTERFUNC2;

    fprintf(fout,
            "Channel: %d, Name: '%s'\n",
            chan->channel_num,
            chan->channel_desc);

    fprintf(fout,
            "VFO: %s, Antenna: %d, Split: %s\n",
            rig_strvfo(chan->vfo),
            chan->ant,
            chan->split == RIG_SPLIT_ON ? "ON" : "OFF");

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->freq) != RIG_OK
            || format_protocol_freq(widthbuf, sizeof(widthbuf), chan->width) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout,
            "Freq:   %s\tMode:   %s\tWidth:   %s\n",
            freqbuf,
            rig_strrmode(chan->mode),
            widthbuf);

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->tx_freq) != RIG_OK
            || format_protocol_freq(widthbuf, sizeof(widthbuf), chan->tx_width) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout,
            "txFreq: %s\ttxMode: %s\ttxWidth: %s\n",
            freqbuf,
            rig_strrmode(chan->tx_mode),
            widthbuf);

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->rptr_offs) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout,
            "Shift: %s, Offset: %s%s, ",
            rig_strptrshift(chan->rptr_shift),
            chan->rptr_offs > 0 ? "+" : "",
            freqbuf);

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->tuning_step) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout, "Step: %s, ", freqbuf);

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->rit) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout, "RIT: %s%s, ", chan->rit > 0 ? "+" : "", freqbuf);

    if (format_protocol_freq(freqbuf, sizeof(freqbuf), chan->xit) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    fprintf(fout, "XIT: %s%s\n", chan->xit > 0 ? "+" : "", freqbuf);

    fprintf(fout, "CTCSS: %u.%uHz, ", chan->ctcss_tone / 10, chan->ctcss_tone % 10);
    fprintf(fout,
            "CTCSSsql: %u.%uHz, ",
            chan->ctcss_sql / 10,
            chan->ctcss_sql % 10);

    fprintf(fout, "DCS: %u.%u, ", chan->dcs_code / 10, chan->dcs_code % 10);
    fprintf(fout, "DCSsql: %u.%u\n", chan->dcs_sql / 10, chan->dcs_sql % 10);

    rig_sprintf_func(prntbuf, sizeof(prntbuf), chan->funcs);
    fprintf(fout, "Functions: %s\n", prntbuf);

    fprintf(fout, "Levels:");

    for (idx = 0; idx < RIG_SETTING_MAX; idx++)
    {
        setting_t level = rig_idx2setting(idx);
        const char *level_s;

        if (!RIG_LEVEL_SET(level)
                || (!rig_has_set_level(rig, level)
                    && !rig_has_get_level(rig, level)))
        {

            continue;
        }

        level_s = rig_strlevel(level);

        if (!level_s || level_s[0] == '\0')
        {
            continue;    /* duh! */
        }

        if (firstloop)
        {
            firstloop = 0;
        }
        else
        {
            fprintf(fout, ",\t");
        }

        if (RIG_LEVEL_IS_FLOAT(level))
        {
            fprintf(fout, " %s: ", level_s);
            PRINT_PROTOCOL_DECIMAL("%g", 100 * chan->levels[idx].f);
            fputc('%', fout);
        }
        else
        {
            fprintf(fout, " %s: %d", level_s, chan->levels[idx].i);
        }
    }

    /* ext_levels */
    for (idx = 0; chan->ext_levels
            && !RIG_IS_EXT_END(chan->ext_levels[idx]); idx++)
    {
        const struct confparams *cfp;
        char lstr[32];

        cfp = rig_ext_lookup_tok(rig, chan->ext_levels[idx].token);

        if (!cfp)
        {
            RETURNFUNC2(-RIG_EINVAL);
        }

        switch (cfp->type)
        {
        case RIG_CONF_STRING:
            fprintf(fout, ",\t %s: %s", cfp->name,
                    chan->ext_levels[idx].val.s != NULL ?
                    chan->ext_levels[idx].val.s : "");
            continue;

        case RIG_CONF_COMBO:
            SNPRINTF(lstr, sizeof(lstr), "%d", chan->ext_levels[idx].val.i);
            break;

        case RIG_CONF_INT:
            if (rigctl_format_decimal(lstr, sizeof(lstr), "%.0f",
                                      chan->ext_levels[idx].val.f) != RIG_OK)
            {
                RETURNFUNC2(-RIG_EINVAL);
            }

            break;

        case RIG_CONF_NUMERIC:
            if (rigctl_format_decimal(lstr, sizeof(lstr), "%g",
                                      chan->ext_levels[idx].val.f) != RIG_OK)
            {
                RETURNFUNC2(-RIG_EINVAL);
            }

            break;

        case RIG_CONF_CHECKBUTTON:
            SNPRINTF(lstr, sizeof(lstr), "%s", chan->ext_levels[idx].val.i ? "ON" : "OFF");
            break;

        case RIG_CONF_BUTTON:
            continue;

        default:
            RETURNFUNC2(request_failure(-RIG_EINTERNAL));
        }

        fprintf(fout, ",\t %s: %s", cfp->name, lstr);
    }

    fprintf(fout, "\n");

    RETURNFUNC2(RIG_OK);
}


/* '1' */
declare_proto_rig(dump_caps)
{
    ENTERFUNC2;

#if 1

    if (rig->caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        char cmd[32];
        SNPRINTF(cmd, sizeof(cmd), "\\dump_caps\n");
        dumpstate(rig, fout);
    }
    else
#endif
    {
        dumpcaps(rig, fout);
    }

    RETURNFUNC2(RIG_OK);
}


/* For rigctld internal use */
declare_proto_rig(dump_state)
{
    int i;
    struct rig_state *rs = STATE(rig);
    char buf[1024];

    ENTERFUNC2;

    /*
     * - Protocol version
     */
#define RIGCTLD_PROT_VER 1
    fprintf(fout, "%d\n", RIGCTLD_PROT_VER);
    fprintf(fout, "%d\n", rig->caps->rig_model);
#if 0 // deprecated -- not one rig uses this
    fprintf(fout, "%d\n", rs->itu_region);
#else  // need to print something to maintain backward compatibility
    fprintf(fout, "%d\n", 0);
#endif

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->rx_range_list[i]); i++)
    {
        PRINT_PROTOCOL_DECIMAL("%"FREQFMT, rs->rx_range_list[i].startf);
        fputc(' ', fout);
        PRINT_PROTOCOL_DECIMAL("%"FREQFMT, rs->rx_range_list[i].endf);
        fprintf(fout, " 0x%"PRXll" %d %d 0x%x 0x%x\n",
                rs->rx_range_list[i].modes,
                rs->rx_range_list[i].low_power,
                rs->rx_range_list[i].high_power,
                rs->rx_range_list[i].vfo,
                rs->rx_range_list[i].ant);
    }

    fprintf(fout, "0 0 0 0 0 0 0\n");

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->tx_range_list[i]); i++)
    {
        PRINT_PROTOCOL_DECIMAL("%"FREQFMT, rs->tx_range_list[i].startf);
        fputc(' ', fout);
        PRINT_PROTOCOL_DECIMAL("%"FREQFMT, rs->tx_range_list[i].endf);
        fprintf(fout, " 0x%"PRXll" %d %d 0x%x 0x%x\n",
                rs->tx_range_list[i].modes,
                rs->tx_range_list[i].low_power,
                rs->tx_range_list[i].high_power,
                rs->tx_range_list[i].vfo,
                rs->tx_range_list[i].ant);
    }

    fprintf(fout, "0 0 0 0 0 0 0\n");

    for (i = 0; i < HAMLIB_TSLSTSIZ && !RIG_IS_TS_END(rs->tuning_steps[i]); i++)
    {
        fprintf(fout,
                "0x%"PRXll" %ld\n",
                rs->tuning_steps[i].modes,
                rs->tuning_steps[i].ts);
    }

    fprintf(fout, "0 0\n");

    for (i = 0; i < HAMLIB_FLTLSTSIZ && !RIG_IS_FLT_END(rs->filters[i]); i++)
    {
        fprintf(fout,
                "0x%"PRXll" %ld\n",
                rs->filters[i].modes,
                rs->filters[i].width);
    }

    fprintf(fout, "0 0\n");

#if 0
    chan_t chan_list[HAMLIB_CHANLSTSIZ]; /*!< Channel list, zero ended */
#endif

    fprintf(fout, "%ld\n", rs->max_rit);
    fprintf(fout, "%ld\n", rs->max_xit);
    fprintf(fout, "%ld\n", rs->max_ifshift);
    fprintf(fout, "%d\n", rs->announces);

    for (i = 0; i < HAMLIB_MAXDBLSTSIZ && rs->preamp[i]; i++)
    {
        fprintf(fout, "%d ", rs->preamp[i]);
    }

    fprintf(fout, "\n");

    for (i = 0; i < HAMLIB_MAXDBLSTSIZ && rs->attenuator[i]; i++)
    {
        fprintf(fout, "%d ", rs->attenuator[i]);
    }

    fprintf(fout, "\n");

    fprintf(fout, "0x%"PRXll"\n", rs->has_get_func);
    fprintf(fout, "0x%"PRXll"\n", rs->has_set_func);
    fprintf(fout, "0x%"PRXll"\n", rs->has_get_level);
    fprintf(fout, "0x%"PRXll"\n", rs->has_set_level);
    fprintf(fout, "0x%"PRXll"\n", rs->has_get_parm);
    fprintf(fout, "0x%"PRXll"\n", rs->has_set_parm);

    // protocol 1 fields are "setting=value"
    // protocol 1 allows fields can be listed/processed in any order
    // protocol 1 fields can be multi-line -- just write the thing to allow for it
    // backward compatible as new values will just generate warnings
    rig_debug(RIG_DEBUG_ERR, "%s: chk_vfo_executed=%d\n", __func__,
              chk_vfo_executed);

    if (chk_vfo_executed) // for 3.3 compatibility
    {
        fprintf(fout, "vfo_ops=0x%x\n", rig->caps->vfo_ops);
        fprintf(fout, "ptt_type=0x%x\n",
                PTTPORT(rig)->type.ptt);
        fprintf(fout, "targetable_vfo=0x%x\n", rig->caps->targetable_vfo);
        fprintf(fout, "has_set_vfo=%d\n", rig->caps->set_vfo != NULL);
        fprintf(fout, "has_get_vfo=%d\n", rig_has_get_vfo(rig));
        fprintf(fout, "has_set_freq=%d\n", rig->caps->set_freq != NULL);
        fprintf(fout, "has_get_freq=%d\n", rig->caps->get_freq != NULL);
        fprintf(fout, "has_set_conf=%d\n", rig->caps->set_conf != NULL);
        fprintf(fout, "has_get_conf=%d\n", rig->caps->get_conf != NULL);
        fprintf(fout, "has_get_position=%d\n", gps_service_has_source(rig));
        fprintf(fout, "has_get_time=%d\n", gps_service_has_time_source(rig));
#if 0
        fprintf(fout, "has_set_parm=%d\n", rig->caps->set_parm != NULL);
        fprintf(fout, "has_get_parm=%d\n", rig->caps->get_parm != NULL);
        fprintf(fout, "parm_gran=0x%x\n", rig->caps->parm_gran);
#endif
        // for the future
//        fprintf(fout, "has_set_trn=%d\n", rig->caps->set_trn != NULL);
//        fprintf(fout, "has_get_trn=%d\n", rig->caps->get_trn != NULL);
        fprintf(fout, "has_power2mW=%d\n", rig->caps->power2mW != NULL);
        fprintf(fout, "has_mW2power=%d\n", rig->caps->mW2power != NULL);
        fprintf(fout, "has_get_ant=%d\n", rig->caps->get_ant != NULL);
        fprintf(fout, "has_set_ant=%d\n", rig->caps->set_ant != NULL);
        fprintf(fout, "timeout=%d\n", rig->caps->timeout);
        fprintf(fout, "rig_model=%d\n", rig->caps->rig_model);
        fprintf(fout, "rigctld_version=%s\n", hamlib_version2);
        rig_sprintf_agc_levels(rig, buf, sizeof(buf));

        if (strlen(buf) > 0) { fprintf(fout, "agc_levels=%s\n", buf); }

        if (rs->ctcss_list)
        {
            fprintf(fout, "ctcss_list=");

            for (i = 0; i < CTCSS_LIST_SIZE && rs->ctcss_list[i] != 0; i++)
            {
                fprintf(fout,
                        " %u.%1u",
                        rs->ctcss_list[i] / 10, rs->ctcss_list[i] % 10);
            }

            fprintf(fout, "\n");
        }

        if (rs->dcs_list)
        {
            fprintf(fout, "dcs_list=");

            for (i = 0; i < DCS_LIST_SIZE && rs->dcs_list[i] != 0; i++)
            {
                fprintf(fout,
                        " %u",
                        rs->dcs_list[i]);
            }

            fprintf(fout, "\n");
        }


        fprintf(fout, "level_gran=");

        for (i = 0; i < RIG_SETTING_MAX; ++i)
        {
            setting_t level = rig_idx2setting(i);

            if (RIG_LEVEL_IS_FLOAT(level))
            {
                fprintf(fout, "%d=", i);
                PRINT_PROTOCOL_DECIMAL("%g", rs->level_gran[i].min.f);
                fputc(',', fout);
                PRINT_PROTOCOL_DECIMAL("%g", rs->level_gran[i].max.f);
                fputc(',', fout);
                PRINT_PROTOCOL_DECIMAL("%g", rs->level_gran[i].step.f);
                fputc(';', fout);
            }
            else
            {
                fprintf(fout, "%d=%d,%d,%d;", i, rs->level_gran[i].min.i,
                        rs->level_gran[i].max.i, rs->level_gran[i].step.i);
            }
        }

        fprintf(fout, "\nparm_gran=");

        for (i = 0; i < RIG_SETTING_MAX; ++i)
        {
            setting_t parm = rig_idx2setting(i);

            if (RIG_PARM_IS_FLOAT(parm))
            {
                fprintf(fout, "%d=", i);
                PRINT_PROTOCOL_DECIMAL("%g", rs->parm_gran[i].min.f);
                fputc(',', fout);
                PRINT_PROTOCOL_DECIMAL("%g", rs->parm_gran[i].max.f);
                fputc(',', fout);
                PRINT_PROTOCOL_DECIMAL("%g", rs->parm_gran[i].step.f);
                fputc(';', fout);
            }
            else if (RIG_PARM_IS_STRING(parm))
            {
                if (rs->parm_gran[i].step.cs != NULL)
                {
                    fprintf(fout, "%d=%s;", i, rs->parm_gran[i].step.cs);
                }
            }
            else
            {
                fprintf(fout, "%d=%d,%d,%d;", i, rs->parm_gran[i].min.i,
                        rs->parm_gran[i].max.i, rs->parm_gran[i].step.i);
            }
        }

        fprintf(fout, "\n");

        rs->rig_model = rig->caps->rig_model;
        fprintf(fout, "rig_model=%d\n", rs->rig_model);
        fprintf(fout, "hamlib_version=%s\n", hamlib_version2);
        fprintf(fout, "done\n");
    }

    RETURNFUNC2(RIG_OK);
}


/* '3' */
declare_proto_rig(dump_conf)
{
    ENTERFUNC2;

    dumpconf(rig, fout);

    RETURNFUNC2(RIG_OK);
}


/* 'Y' */
declare_proto_rig(set_ant)
{
    int ant;
    value_t option; // some rigs have a another option for the antenna

    ENTERFUNC2;

    if (parse_antenna_number(arg1, 1, &ant) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    CHKSCN1ARG(sscanf(arg2, "%d", &option.i)); // assuming they are integer values

    RETURNFUNC2(rig_set_ant(rig, vfo, rig_idx2setting(ant - 1), option));
}


/* 'y' */
declare_proto_rig(get_ant)
{
    int status;
    int ant;
    ant_t ant_curr, ant_tx, ant_rx;
    value_t option;
    char antbuf[64];

    ENTERFUNC2;

    if (parse_antenna_number(arg1, 0, &ant) != RIG_OK)
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    if (ant == 0) // then we want the current antenna info
    {
        status = rig_get_ant(rig, vfo, RIG_ANT_CURR, &option, &ant_curr, &ant_tx,
                             &ant_rx);
    }
    else
    {
        status = rig_get_ant(rig, vfo, rig_idx2setting(ant - 1), &option, &ant_curr,
                             &ant_tx, &ant_rx);
    }

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    rig_sprintf_ant(antbuf, sizeof(antbuf), ant_curr);
    fprintf(fout, "%s%c", antbuf, resp_sep);
    //fprintf(fout, "%d%c", rig_setting2idx(ant_curr)+1, resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%d%c", option.i, resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg3);
    }

    rig_sprintf_ant(antbuf, sizeof(antbuf), ant_tx);
    fprintf(fout, "%s%c", antbuf, resp_sep);
    //fprintf(fout, "%d%c", rig_setting2idx(ant_tx)+1, resp_sep);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg4);
    }

    rig_sprintf_ant(antbuf, sizeof(antbuf), ant_rx);
    fprintf(fout, "%s%c", antbuf, resp_sep);
    //fprintf(fout, "%d%c", rig_setting2idx(ant_rx)+1, resp_sep);

    RETURNFUNC2(status);
}


/* '*' */
declare_proto_rig(reset)
{
    int reset;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &reset));

    RETURNFUNC2(rig_reset(rig, (reset_t) reset));
}


/* 'b' */
declare_proto_rig(send_morse)
{
    ENTERFUNC2;

    RETURNFUNC2(rig_send_morse(rig, vfo, arg1));
}

/* 0xvv */
declare_proto_rig(stop_morse)
{
    ENTERFUNC2;

    RETURNFUNC2(rig_stop_morse(rig, vfo));
}

declare_proto_rig(wait_morse)
{
    ENTERFUNC2;

    RETURNFUNC2(rig_wait_morse(rig, vfo));
}

/* '8' */
declare_proto_rig(send_voice_mem)
{
    int ch;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &ch));

    RETURNFUNC2(rig_send_voice_mem(rig, vfo, ch));
}

declare_proto_rig(stop_voice_mem)
{
    ENTERFUNC2;
    RETURNFUNC2(rig_stop_voice_mem(rig, vfo));
}

declare_proto_rig(send_dtmf)
{
    ENTERFUNC2;

    RETURNFUNC2(rig_send_dtmf(rig, vfo, arg1));
}


declare_proto_rig(recv_dtmf)
{
    int status;
    int len;
    char digits[MAXARGSZ];

    ENTERFUNC2;

    len = MAXARGSZ - 1;
    status = rig_recv_dtmf(rig, vfo, digits, &len);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if (interactive && prompt)
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%s\n", digits);

    RETURNFUNC2(status);
}


/* '0x87' */
declare_proto_rig(set_powerstat)
{
    int stat;
    int retval;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &stat));

    retval = rig_set_powerstat(rig, (powerstat_t) stat);

    if (retval == RIG_OK)
    {
        rig_powerstat = stat; // update our global so others can see powerstat
    }

    RETURNFUNC2(retval);
}


/* '0x88' */
declare_proto_rig(get_powerstat)
{
    int status;
    powerstat_t stat;

    ENTERFUNC2;

    status = rig_get_powerstat(rig, &stat);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d%c", stat, resp_sep);
    rig_powerstat = stat; // update our global so others can see powerstat

    RETURNFUNC2(status);
}

static int hasbinary(char *s, int len)
{
    for (int i = 0; i < len; ++i)
    {
        if (!isascii(s[i])) { return (1); }
    }

    return 0;
}

static int hex_digit_value(char digit)
{
    if (digit >= '0' && digit <= '9')
    {
        return digit - '0';
    }

    digit = tolower((unsigned char)digit);

    if (digit >= 'a' && digit <= 'f')
    {
        return digit - 'a' + 10;
    }

    return -1;
}

static int has_binary_command_prefix(const char *command)
{
    while (isspace((unsigned char) * command))
    {
        command++;
    }

    if ((command[0] == 'x' || command[0] == 'X')
            && isxdigit((unsigned char)command[1]))
    {
        return 1;
    }

    return command[0] == '\\' && command[1] == '0'
           && (command[2] == 'x' || command[2] == 'X');
}

static int decode_binary_command(const char *command, char *decoded,
                                 size_t decoded_size, int *decoded_length)
{
    const char *p = command;
    size_t length = 0;

    while (1)
    {
        int bytes_in_group = 0;

        while (isspace((unsigned char) * p))
        {
            p++;
        }

        if (*p == '\0')
        {
            break;
        }

        if (*p == '\\' && p[1] == '0' && (p[2] == 'x' || p[2] == 'X'))
        {
            p += 3;
        }
        else if (*p == 'x' || *p == 'X')
        {
            p++;
        }
        else
        {
            return -RIG_EINVAL;
        }

        while (isxdigit((unsigned char) * p))
        {
            int high = hex_digit_value(p[0]);
            int low = hex_digit_value(p[1]);

            if (low < 0 || length + 1 >= decoded_size)
            {
                return -RIG_EINVAL;
            }

            decoded[length++] = (char)((high << 4) | low);
            bytes_in_group++;
            p += 2;
        }

        if (bytes_in_group == 0)
        {
            return -RIG_EINVAL;
        }

        if (*p != '\0' && !isspace((unsigned char) * p) && *p != '\\'
                && *p != 'x' && *p != 'X')
        {
            return -RIG_EINVAL;
        }
    }

    if (length == 0)
    {
        return -RIG_EINVAL;
    }

    decoded[length] = '\0';
    *decoded_length = (int)length;
    return RIG_OK;
}

/*
 * Special debugging purpose send command display reply until there's a
 * timeout.
 *
 * 'w' and 'W'
 */
extern int flrig_cat_string2(RIG *rig, const char *arg, char *value,
                             int value_size);
extern int flrig_cat_string(RIG *rig, const char *arg);

// bound on discarding non-matching CI-V frames, per expected reply, so a
// noisy/shared bus can't loop forever
#define ICOM_CIV_MAX_DISCARD_FRAMES 8
#define ICOM_CIV_FRAME_MAX 512

// number of case-insensitive "xfd" occurrences in s, which may be NULL
static int count_xfd(const char *s)
{
    int count = 0;

    for (; s != NULL && *s != '\0'; s++)
    {
        if (strncasecmp(s, "xfd", 3) == 0)
        {
            count++;
        }
    }

    return count;
}

/*
 * Collects the CI-V frames addressed to ctrl_id into out, at most limit bytes
 * and at most expected_frames frames. Each frame is read whole, up to its
 * 0xFD, so the limit applies to the frames kept and never to the ones
 * discarded: frames addressed to anyone else, such as the echo of our own
 * request or traffic for another controller, are dropped. A timeout ends the
 * collection with whatever has arrived. The kept length goes to out_len.
 */
static int icom_collect_replies(hamlib_port_t *rp, unsigned char ctrl_id,
                                int expected_frames, int limit,
                                unsigned char *out, int *out_len)
{
    static const char frame_end[] = { (char)0xfd, 0 };
    unsigned char frame[ICOM_CIV_FRAME_MAX];
    int discarded = 0;
    int kept = 0;

    *out_len = 0;

    while (kept < expected_frames && *out_len < limit)
    {
        int n = read_string(rp, frame, sizeof(frame), frame_end, 1, 0, 1);
        int room;

        if (n == -RIG_ETIMEOUT || n == 0)
        {
            return RIG_OK;
        }

        if (n < 0)
        {
            return n;
        }

        if (n >= 4 && frame[0] == 0xfe && frame[1] == 0xfe
                && frame[2] != ctrl_id)
        {
            // with echo, every command in the request adds one frame here
            if (++discarded > ICOM_CIV_MAX_DISCARD_FRAMES * expected_frames)
            {
                rig_debug(RIG_DEBUG_ERR,
                          "%s: gave up after discarding %d non-matching "
                          "CI-V frames\n", __func__, discarded - 1);
                return -RIG_EPROTO;
            }

            rig_debug(RIG_DEBUG_TRACE,
                      "%s: discarding CI-V echo/foreign frame #%d "
                      "(to=0x%02X from=0x%02X, %d bytes)\n",
                      __func__, discarded, frame[2], frame[3], n);
            continue;
        }

        room = limit - *out_len;
        memcpy(out + *out_len, frame, n < room ? n : room);
        *out_len += n < room ? n : room;
        kept++;
    }

    return RIG_OK;
}

declare_proto_rig(send_cmd)
{
    int retval;
    hamlib_port_t *rp = RIGPORT(rig);
    int backend_num, cmd_len;
#define BUFSZ 512
    char bufcmd[BUFSZ * 5]; // allow for 5 chars for each binary
    unsigned char buf[BUFSZ];
    char eom_buf[4] = { 0xa, 0xd, 0, 0 };
    int binary = 0;
    int rxbytes = BUFSZ;
    int requested_rxbytes = -1;
    int cmdcount = 1;
    int simulate = rig->caps->rig_model == RIG_MODEL_DUMMY ||
                   rig->caps->rig_model == RIG_MODEL_NONE ||
                   rp->rig == RIG_PORT_NONE;
    int raw_locked = 0;
    int write_result = RIG_OK;

    ENTERFUNC2;

    if (arg1 == NULL || arg1[0] == '\0')
    {
        RETURNFUNC2(-RIG_EINVAL);
    }

    if (arg2 != NULL)
    {
        char *endptr;
        long value;

        errno = 0;
        value = strtol(arg2, &endptr, 10);

        if (endptr != arg2)
        {
            if (*endptr != '\0' || errno == ERANGE || value < 0
                    || value >= BUFSZ)
            {
                RETURNFUNC2(-RIG_EINVAL);
            }

            requested_rxbytes = (int)value;
        }
    }

    /*
     * binary protocols enter values as \0xZZ\0xYY..
     */
    backend_num = RIG_BACKEND_NUM(rig->caps->rig_model);

    rig_debug(RIG_DEBUG_TRACE, "%s: backend_num=%d\n", __func__, backend_num);

    if (rig->caps->rig_model == RIG_MODEL_FLRIG)
    {
        // call flrig raw send function cat_string or cat_priority_string
        flrig_cat_string2(rig, arg1, (char *)buf, sizeof(buf));
        fwrite(cmd->arg2, 1, strlen(cmd->arg2), fout); /* i.e. "Frequency" */
        fprintf(fout, ": %s\n", buf);
        RETURNFUNC2(RIG_OK);
    }

    // need to move the eom_buf to rig-specific backends
    // we'll let KENWOOD backends use the ; char in the rigctl commands
    if (backend_num == RIG_KENWOOD || backend_num == RIG_YAESU)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: KENWOOD\n", __func__);
//        eom_buf[0] = 0;
        send_cmd_term = 0;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: arg1=%s\n", __func__, arg1);

    if (send_cmd_term == -1
            || backend_num == RIG_ICOM
            || backend_num == RIG_KACHINA
            || backend_num == RIG_MICROTUNE
            || (has_binary_command_prefix(arg1)
                && (rig->caps->rig_model != RIG_MODEL_NETRIGCTL))
       )
    {
        int decode_status;

        rig_debug(RIG_DEBUG_TRACE, "%s: send_cmd_term==-1, arg1=%s\n", __func__, arg1);

        decode_status = decode_binary_command(arg1, bufcmd, BUFSZ, &cmd_len);

        if (decode_status != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: expecting binary hex bytes such as x00 xff, \\0x00\\0xff, x00ff, or x00xff\n",
                      __func__);
            RETURNFUNC2(decode_status);
        }

        /* must save length to allow 0x00 to be sent as part of a command */
        /* no End Of Message chars */
        eom_buf[0] = '\0';

        /* a CI-V frame always ends with 0xFD; the radio waits for it */
        if (backend_num == RIG_ICOM && cmd_len > 0
                && (unsigned char)bufcmd[cmd_len - 1] != 0xfd)
        {
            bufcmd[cmd_len++] = (char)0xfd;
        }
    }
    else if (rig->caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: we're netrigctl#2\n", __func__);

        //SNPRINTF(bufcmd, sizeof(bufcmd), "%s %s\n", cmd->cmd, arg1);
        if (cmd->cmd == 'w')
        {
            SNPRINTF(bufcmd, sizeof(bufcmd), "%c %s\n", cmd->cmd, arg1);
        }
        else
        {
            int nbytes = 0;
            int n = sscanf(arg2, "%d", &nbytes);

            if (n == 1) {SNPRINTF(bufcmd, sizeof(bufcmd), "%c %s %d\n", cmd->cmd, arg1, nbytes);}
            else {SNPRINTF(bufcmd, sizeof(bufcmd), "%c %s %s\n", cmd->cmd, arg1, arg2);}
        }

        cmd_len = strlen(bufcmd);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd=%s, len=%d\n", __func__, bufcmd, cmd_len);
    }
    else
    {
        char tmpbuf[64];
        /* text protocol */
        strncpy(bufcmd, arg1, BUFSZ - 1);
        strtok(bufcmd, "\0xa\0xd");
        bufcmd[BUFSZ - 2] = '\0';
        cmd_len = strlen(bufcmd);
        rig_debug(RIG_DEBUG_TRACE, "%s: bufcmd=%s\n", __func__, bufcmd);

        /* Automatic termination char */
        if (send_cmd_term != 0)
        {
            bufcmd[cmd_len++] = send_cmd_term;
        }

        eom_buf[2] = send_cmd_term;

        SNPRINTF(tmpbuf, sizeof(tmpbuf), "0x%02x 0x%02x 0x%02x", eom_buf[0], eom_buf[1],
                 eom_buf[2]);

        rig_debug(RIG_DEBUG_TRACE, "%s: text protocol, send_cmd_term=%s\n", __func__,
                  tmpbuf);
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: rigport=%d, bufcmd=%s, cmd_len=%d\n", __func__,
              rp->fd, hasbinary(bufcmd, cmd_len) ? "BINARY" : bufcmd, cmd_len);

    if (!simulate && rig->caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        retval = rig_raw_io_begin(rig, (const unsigned char *)bufcmd, cmd_len,
                                  &raw_locked);

        if (retval != RIG_OK)
        {
            RETURNFUNC2(retval);
        }
    }

    set_transaction_active(rig);

    if (simulate)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: simulating response for model %s\n",
                  __func__, rig->caps->model_name);
    }
    else
    {
        rig_flush(rp);

        // we don't want the 'w' command to wait too long
        int save_retry = rp->retry;
        rp->retry = 0;
        retval = write_block(rp, (unsigned char *) bufcmd, cmd_len);
        write_result = retval;
        rp->retry = save_retry;

        if (retval != RIG_OK)
        {
            rig_flush_force(rp, 1);
            set_transaction_inactive(rig);
            goto out;
        }
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: debug Cmd\n", __func__);
        fwrite(cmd->arg2, 1, strlen(cmd->arg2), fout); /* i.e. "Frequency" */
        fwrite(": ", 1, 2, fout); /* i.e. "Frequency" */
    }

    retval = 0;

    if (strstr(arg1, ";") || arg2[0] == ';')
    {
        const char *p = strchr(arg1, ';');

        while (p)
        {
            cmdcount++;
            p = strchr(p + 1, ';');
        }

        // Kenwood, Yaeus, and similar
        eom_buf[0] = ';';
        eom_buf[1] = 0;
    }
    // rigctld answers a NET rigctl client with a text line, not a CI-V frame
    else if (rig->caps->rig_model != RIG_MODEL_NETRIGCTL
             && (count_xfd(arg1) > 0 || count_xfd(arg2) > 0))
    {
        // ICOM answer terminator
        eom_buf[0] = 0xfd;
        eom_buf[1] = 0;
        cmdcount += count_xfd(arg1);
    }

    if (backend_num == RIG_ICOM && !simulate)
    {
        // our controller ID is the "from" byte after the preamble; the
        // preamble can be longer than two 0xFE bytes (power-on frames)
        unsigned char ctrl_id = 0xe0;
        int replies = 0;
        int limit = requested_rxbytes >= 0 ? requested_rxbytes : BUFSZ;
        int len = 0;
        int i = 0;

        while (i < cmd_len && (unsigned char)bufcmd[i] == 0xfe)
        {
            i++;
        }

        if (i >= 2 && i + 1 < cmd_len)
        {
            ctrl_id = (unsigned char)bufcmd[i + 1];
        }

        // one reply is expected per command in the request
        for (i = 0; i < cmd_len; i++)
        {
            if ((unsigned char)bufcmd[i] == 0xfd)
            {
                replies++;
            }
        }

        retval = icom_collect_replies(rp, ctrl_id, replies, limit, buf, &len);
        rig_flush_force(rp, 1);
        set_transaction_inactive(rig);

        if (retval != RIG_OK)
        {
            RETURNFUNC2(retval);
        }

        if (len > 0)
        {
            char *hexbuf = calloc(len * 5 + 1, 1);

            if (hexbuf == NULL)
            {
                RETURNFUNC2(-RIG_ENOMEM);
            }

            for (int i = 0; i < len; ++i)
            {
                char hex[8];
                SNPRINTF(hex, sizeof(hex), "\\0x%02X", buf[i]);
                strcat(hexbuf, hex);
            }

            rig_debug(RIG_DEBUG_TRACE, "%s: binary=%s, len=%d\n", __func__,
                      hexbuf, len);
            fprintf(fout, "%s %d\n", hexbuf, len);
            free(hexbuf);
        }

        RETURNFUNC2(RIG_OK);
    }

    do
    {
        int hexval;
        rxbytes = requested_rxbytes >= 0 ? requested_rxbytes : BUFSZ;

        if (arg2) // see if we have bytes or a hexval for terminating the 'W' command
        {
            if (sscanf(arg2, "\\0x%2x", &hexval) == 1)
            {
                eom_buf[0] = hexval;
            }
        }

        if (rxbytes > 0 && rxbytes != BUFSZ)
        {
            ++rxbytes;  // need length + 1 for end of string
            eom_buf[0] = 0;
        }

        if (simulate)
        {
            if (retval == 0)
            {
                // Simulate a response by copying the command
                memcpy(buf, bufcmd, cmd_len);
                retval = cmd_len;
            }
            else
            {
                retval = 0;
            }
        }
        else
        {
            /* Assumes CR or LF is end of line char for all ASCII protocols. */
            retval = read_string(rp, buf, rxbytes, eom_buf,
                                 strlen(eom_buf), 0, 1);

            if (retval < 0)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: read_string error %s\n", __func__,
                          rigerror(retval));
                break;
            }
        }


        if (retval < BUFSZ)
        {
            buf[retval] = '\0';
        }
        else
        {
            buf[BUFSZ - 1] = '\0';
        }

        //if (rig->caps->rig_model != RIG_MODEL_NETRIGCTL)
        {
            // see if we have binary being returned
            binary = hasbinary((char *)buf, retval);
        }

        if (binary)   // convert our buf to a hex representation
        {
            char hex[8];
            int hexbufbytes = retval * 6;
            char *hexbuf = calloc(hexbufbytes, 1);
            rig_debug(RIG_DEBUG_VERBOSE, "%s: sending binary, hexbuf size=%d\n", __func__,
                      hexbufbytes);
            hexbuf[0] = 0;

            for (int i = 0; i < retval; ++i)
            {
                SNPRINTF(hex, sizeof(hex), "\\0x%02X", (unsigned char)buf[i]);

                if ((strlen(hexbuf) + strlen(hex) + 1) >= hexbufbytes)
                {
                    hexbufbytes *= 2;
                    rig_debug(RIG_DEBUG_TRACE, "%s: doubling hexbuf size to %d\n", __func__,
                              hexbufbytes);
                    hexbuf = realloc(hexbuf, hexbufbytes);
                }

                strncat(hexbuf, hex, hexbufbytes - 1);
            }

            rig_debug(RIG_DEBUG_TRACE, "%s: binary=%s, retval=%d\n", __func__, hexbuf,
                      retval);

            rig_flush_force(rp, 1);
            set_transaction_inactive(rig);
            fprintf(fout, "%s %d\n", hexbuf, retval);
            free(hexbuf);
            retval = RIG_OK;
            goto out;
        }
        else
        {
            // we should be in printable ASCII here
            fprintf(fout, "%s%c", buf, cmdcount == 1 ? '\n' : '\0');
        }
    }
    while ((retval > 0 && rxbytes == BUFSZ && eom_buf[0] != ';'
            && (unsigned char)eom_buf[0] != 0xfd) || --cmdcount > 1);

    rig_flush_force(rp, 1);
    set_transaction_inactive(rig);

    // we use fwrite in case of any nulls in binary return
    if (binary) { fwrite(buf, 1, retval, fout); }

    if (binary)
    {
        fwrite("\n", 1, 1, fout);
    }

    if (retval > 0 || retval == -RIG_ETIMEOUT)
    {
        retval = RIG_OK;
    }

out:

    if (raw_locked)
    {
        rig_raw_io_end(rig, write_result, raw_locked);
    }

    RETURNFUNC2(retval);
}


/* '0xf0'--test if rigctld called with -o|--vfo option */
declare_proto_rig(chk_vfo)
{
    ENTERFUNC2;

    rig_debug(RIG_DEBUG_ERR, "%s: **********************************\n", __func__);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);    /* i.e. "Frequency" */
    }

    fprintf(fout, "%d\n", *vfo_opt);

    chk_vfo_executed = 1; // this allows us to control dump_state version

    RETURNFUNC2(RIG_OK);
}

/* '(' -- turn vfo option on */
declare_proto_rig(set_vfo_opt)
{
    int opt = 0;
    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &opt));
    *vfo_opt = STATE(rig)->vfo_opt = opt;
    RETURNFUNC2(rig_set_vfo_opt(rig, opt));
}

/* '0xf1'--halt rigctld daemon */
declare_proto_rig(halt)
{
    /* a bit rough, TODO: clean daemon shutdown */
    exit(0);

    return (RIG_OK);
}


/* '0x8c'--pause processing */
declare_proto_rig(pause)
{
    unsigned seconds;

    CHKSCN1ARG(sscanf(arg1, "%u", &seconds));
    sleep(seconds);

    return (RIG_OK);
}

static int rigctld_password_check(const char *secret)
{
    unsigned char difference = 0;

    if (strlen(secret) != HAMLIB_SECRET_LENGTH)
    {
        return 0;
    }

    for (int i = 0; i < HAMLIB_SECRET_LENGTH; i++)
    {
        difference |= (unsigned char)secret[i]
                      ^ (unsigned char)rigctld_secret[i];
    }

    return difference == 0;
}

/* 0x98 */
declare_proto_rig(password)
{
    int retval = -RIG_EPROTO;
    const char *key = arg1;
    struct handle_data *connection;
    int was_authenticated;

    ENTERFUNC2;

    if (is_rigctld)
    {
        retval = rigctld_password_check(key);
        connection = rigctl_connection();
        was_authenticated = connection && connection->is_passwordOK;

        if (connection && retval == 1)
        {
            connection->is_passwordOK = 1;
            connection->auth_failures = 0;

            if (connection->client_pool)
            {
                rigctld_client_set_authenticated(connection->client_pool,
                                                 connection->client_slot, 1);
            }

            retval = RIG_OK;
        }
        else
        {
            if (connection)
            {
                connection->is_passwordOK = 0;

                if (was_authenticated && connection->client_pool)
                {
                    rigctld_client_set_authenticated(connection->client_pool,
                                                     connection->client_slot, 0);
                }

                if (connection->auth_failures < UINT_MAX)
                {
                    connection->auth_failures++;
                }
            }

            retval = -RIG_ESECURITY;
        }
    }
    else
    {
        retval = rig_password(rig, key);
        //retval = RIG_OK;
    }

    if (retval == RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: #1 password OK\n", __func__);
        //fprintf(fout, "Logged in\n");
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: password error\n", __func__);
    }

    RETURNFUNC2(retval);
}

#if 0 // don't think we need this yet
/* 0x99 */
declare_proto_rig(set_password)
{
    char secret[HAMLIB_SECRET_LENGTH + 1];
    rigctld_password_configure(arg1, secret);
    return (RIG_OK);
}
#endif

/* '0x8d' */
declare_proto_rig(set_twiddle)
{
    int seconds;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &seconds));

    RETURNFUNC2(rig_set_twiddle(rig, seconds));
}

/* '0x97' */
declare_proto_rig(set_uplink)
{
    int val;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &val));

    RETURNFUNC2(rig_set_uplink(rig, val));
}



/* '0x8e' */
declare_proto_rig(get_twiddle)
{
    int status;
    int seconds;

    ENTERFUNC2;

    status = rig_get_twiddle(rig, &seconds);

    if (status != RIG_OK)
    {
        RETURNFUNC2(status);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d\n", seconds);

    RETURNFUNC2(status);
}

/* '0x95' */
declare_proto_rig(set_cache)
{
    int ms;

    ENTERFUNC2;

    CHKSCN1ARG(sscanf(arg1, "%d", &ms));

    RETURNFUNC2(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, ms));
}


/* '0x96' */
declare_proto_rig(get_cache)
{
    int ms;

    ENTERFUNC2;

    ms = rig_get_cache_timeout_ms(rig, HAMLIB_CACHE_ALL);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    fprintf(fout, "%d\n", ms);

    RETURNFUNC2(RIG_OK);
}

/* '0xf8' */
declare_proto_rig(set_clock)
{
    int year, mon, day, hour = -1, min = -1, sec = 0;
    double msec = -1;
    int utc_offset = 0;
    int status;
    char timebuf[64];

    ENTERFUNC2;

    if (arg1 && strcasecmp(arg1, "local") == 0)
    {
        date_strget(timebuf, sizeof(timebuf), 1);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: local time set = %s\n", __func__, timebuf);
        status = parse_protocol_clock(timebuf, &year, &mon, &day, &hour, &min,
                                      &sec, &msec, &utc_offset);
    }
    else if (arg1 && strcasecmp(arg1, "utc") == 0)
    {
        date_strget(timebuf, sizeof(timebuf), 0);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: utc time set = %s\n", __func__, timebuf);
        status = parse_protocol_clock(timebuf, &year, &mon, &day, &hour, &min,
                                      &sec, &msec, &utc_offset);
    }
    else
    {
        status = parse_protocol_clock(arg1, &year, &mon, &day, &hour, &min,
                                      &sec, &msec, &utc_offset);
    }

    if (status != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: '%s' not valid time format\n", __func__,
                  arg1 ? arg1 : "(null)");
        RETURNFUNC2(-RIG_EINVAL);
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: %04d-%02d-%02dT%02d:%02d:%02d.%0.3f%s%02d\n",
              __func__, year, mon, day, hour, min, sec, msec, utc_offset >= 0 ? "+" : "-",
              (unsigned)abs(utc_offset));

    rig_debug(RIG_DEBUG_VERBOSE, "%s: utc_offset=%d\n", __func__, utc_offset);

    RETURNFUNC2(rig_set_clock(rig, year, mon, day, hour, min, sec, msec,
                              utc_offset));
}

/* '0xf9' */
declare_proto_rig(get_clock)
{
    //char option[64];
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int min = 0;
    int sec = 0;
    int utc_offset = 0;
    int aoffset;
    int retval;
    double msec = 0.0;

    ENTERFUNC2;

    //CHKSCN1ARG(sscanf(arg1, "%63s", option));

    retval = rig_get_clock(rig, &year, &month, &day, &hour, &min, &sec, &msec,
                           &utc_offset);

    if (retval != RIG_OK)
    {
        return retval;
    }

    aoffset = abs(utc_offset);
    fprintf(fout, "%04d-%02d-%02dT%02d:%02d:", year, month, day, hour, min);

    if (print_protocol_decimal(fout, "%06.3f", sec + msec / 1000) != RIG_OK)
    {
        return -RIG_EINVAL;
    }

    fprintf(fout, "%s%02d:%02d\n", utc_offset >= 0 ? "+" : "-",
            aoffset / 100, aoffset % 100);

    return retval;
}

/* One line of \get_position or \get_time: the key when the output is labelled,
 * then the value, which is empty when it is not known. */
static void print_position_line(FILE *fout, int labelled, const char *key,
                                const char *value, char resp_sep)
{
    if (labelled)
    {
        fprintf(fout, "%s: ", key);
    }

    fprintf(fout, "%s%c", value, resp_sep);
}


/* The same for a number, with a decimal point in any locale. */
static void print_position_number(FILE *fout, int labelled, const char *key,
                                  int known, const char *format, double number,
                                  char resp_sep)
{
    char value[64] = "";

    if (known && rigctl_format_decimal(value, sizeof(value), format,
                                       number) != RIG_OK)
    {
        value[0] = '\0';
    }

    print_position_line(fout, labelled, key, value, resp_sep);
}


/* The fix time as ISO 8601 UTC. Leaves value empty if it cannot be told. */
static void format_position_time(char *value, size_t value_size,
                                 const struct rig_position *pos)
{
    time_t seconds = (time_t) pos->fix_seconds;
    struct tm utc;
#ifdef _WIN32
    /* gmtime is thread-safe on Windows, and mingw may lack gmtime_r */
    const struct tm *result = gmtime(&seconds);

    if (result == NULL)
    {
        return;
    }

    utc = *result;
#else

    if (gmtime_r(&seconds, &utc) == NULL)
    {
        return;
    }

#endif

    snprintf(value, value_size, "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
             utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
             utc.tm_min, utc.tm_sec, (unsigned)(pos->fix_millis % 1000));
}


/* '0xfa' */
declare_proto_rig(get_position)
{
    struct rig_position pos;
    char locator[7] = "";
    char satellites[16] = "";
    char fix_time[64] = "";
    char age[16];
    int labelled = (interactive && prompt)
                   || (interactive && !prompt && ext_resp);
    int retval;

    ENTERFUNC2;

    memset(&pos, 0, sizeof(pos));
    retval = rig_get_position(rig, &pos);

    if (retval != RIG_OK)
    {
        RETURNFUNC2(retval);
    }

    int has_latlon = (pos.valid & RIG_POSITION_VALID_LATLON) != 0;

    if (has_latlon && longlat2locator(pos.longitude, pos.latitude, locator,
                                      3) != RIG_OK)
    {
        locator[0] = '\0';
    }

    if (pos.valid & RIG_POSITION_VALID_SATELLITES)
    {
        snprintf(satellites, sizeof(satellites), "%d", (int) pos.satellites);
    }

    if (pos.valid & RIG_POSITION_VALID_FIX_TIME)
    {
        format_position_time(fix_time, sizeof(fix_time), &pos);
    }

    snprintf(age, sizeof(age), "%u", (unsigned) pos.age_ms);

    print_position_number(fout, labelled, "Latitude", has_latlon, "%.6f",
                          pos.latitude, resp_sep);
    print_position_number(fout, labelled, "Longitude", has_latlon, "%.6f",
                          pos.longitude, resp_sep);
    print_position_number(fout, labelled, "Altitude",
                          pos.valid & RIG_POSITION_VALID_ALTITUDE, "%.1f",
                          pos.altitude, resp_sep);
    print_position_line(fout, labelled, "Locator", locator, resp_sep);
    print_position_line(fout, labelled, "Fix", gps_fix_str(pos.fix), resp_sep);
    print_position_line(fout, labelled, "Origin", gps_origin_str(pos.origin),
                        resp_sep);
    print_position_line(fout, labelled, "Satellites", satellites, resp_sep);
    print_position_number(fout, labelled, "HDOP",
                          pos.valid & RIG_POSITION_VALID_HDOP, "%.1f",
                          pos.hdop, resp_sep);
    print_position_number(fout, labelled, "Speed",
                          pos.valid & RIG_POSITION_VALID_SPEED, "%.2f",
                          pos.speed, resp_sep);
    print_position_number(fout, labelled, "Course",
                          pos.valid & RIG_POSITION_VALID_COURSE, "%.1f",
                          pos.course, resp_sep);
    print_position_line(fout, labelled, "FixTime", fix_time, resp_sep);
    print_position_line(fout, labelled, "Age", age, resp_sep);
    print_position_line(fout, labelled, "Stale",
                        pos.flags & RIG_POSITION_FLAG_STALE ? "1" : "0",
                        resp_sep);

    RETURNFUNC2(RIG_OK);
}

/* '0xfb' */
declare_proto_rig(get_time)
{
    struct rig_time t;
    char utc[32];
    char uncertainty[16] = "";
    char age[16] = "";
    int labelled = (interactive && prompt)
                   || (interactive && !prompt && ext_resp);
    int retval;

    ENTERFUNC2;

    memset(&t, 0, sizeof(t));
    retval = rig_get_time(rig, &t);

    if (retval != RIG_OK)
    {
        RETURNFUNC2(retval);
    }

    /* leaves utc empty for a time it cannot write */
    gps_time_format(t.seconds, (uint32_t)(t.picoseconds / 1000000000), utc,
                    sizeof(utc));

    if (t.uncertainty_ms != 0)
    {
        snprintf(uncertainty, sizeof(uncertainty), "%u",
                 (unsigned) t.uncertainty_ms);
    }

    if (t.valid & RIG_TIME_VALID_AGE)
    {
        snprintf(age, sizeof(age), "%u", (unsigned) t.age_ms);
    }

    print_position_line(fout, labelled, "UTC", utc, resp_sep);
    print_position_line(fout, labelled, "Source",
                        gps_time_source_str(t.source), resp_sep);
    print_position_line(fout, labelled, "Accuracy",
                        gps_time_accuracy_str(t.accuracy), resp_sep);
    print_position_line(fout, labelled, "Locked",
                        t.flags & RIG_STREAM_TIME_FLAG_LOCKED ? "1" : "0",
                        resp_sep);
    print_position_line(fout, labelled, "Holdover",
                        t.flags & RIG_STREAM_TIME_FLAG_HOLDOVER ? "1" : "0",
                        resp_sep);
    print_position_line(fout, labelled, "Uncertainty", uncertainty, resp_sep);
    print_position_number(fout, labelled, "HostOffset",
                          t.valid & RIG_TIME_VALID_HOST_OFFSET, "%.3f",
                          t.host_offset_us / 1000.0, resp_sep);
    print_position_line(fout, labelled, "Age", age, resp_sep);

    RETURNFUNC2(RIG_OK);
}

char rig_resp_sep = '\n';
/* '0xa0' */
declare_proto_rig(set_separator)
{
    CHKSCN1ARG(sscanf(arg1, "%c", &rig_resp_sep));
    rig_debug(RIG_DEBUG_ERR, "%s: arg1=%s, resp_sep=0x%x, %p\n", __func__, arg1,
              (unsigned int)rig_resp_sep, &rig_resp_sep);
    return RIG_OK;
}

/* '0xa1' */
declare_proto_rig(get_separator)
{
    char buf[32];

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    sprintf(buf, "0x%x", rig_resp_sep);

    fprintf(fout, "%s\n", buf);
    return RIG_OK;
}

/* '0xa2' */
declare_proto_rig(set_lock_mode)
{
    int lock;
    int retval;
    rig_debug(RIG_DEBUG_TRACE, "%s:\n", __func__);
    CHKSCN1ARG(sscanf(arg1, "%d", &lock));

    if (is_rigctld)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rigctld lock\n", __func__);
        lock_mode = lock;
        retval = RIG_OK;
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig lock\n", __func__);
        retval =  rig_set_lock_mode(rig, lock);
    }

    return retval;
}

/* '0xa3' */
declare_proto_rig(get_lock_mode)
{
    int retval;
    int lock;

    rig_debug(RIG_DEBUG_TRACE, "%s:\n", __func__);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg1);
    }

    if (is_rigctld)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rigctld lock\n", __func__);
        lock = lock_mode;
        retval = RIG_OK;
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig lock\n", __func__);
        retval = rig_get_lock_mode(rig, &lock);
    }

    if (retval != RIG_OK)
    {
        return retval;
    }

    fprintf(fout, "%d\n", lock);
    return RIG_OK;
}


static int parse_hex(const char *s, unsigned char *buf, int len)
{
    int i = 0;
    const char *p = s;

    while (*p != '\0')
    {
        while (*p == ';' || *p == ':')
        {
            ++p;
        }

        if (*p == '\0')
        {
            break;
        }

        const char *token_end = p + strcspn(p, ";:");
        const char *digits;

        if (token_end - p >= 2 && strncmp(p, "0x", 2) == 0)
        {
            digits = p + 2;
        }
        else if (p[0] == 'x')
        {
            digits = p + 1;
        }
        else
        {
            digits = NULL;
        }

        size_t digits_len = digits == NULL ? 0 : token_end - digits;

        if (digits_len == 0 || digits_len > 2 || i >= len)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: invalid or oversized binary data '%s'\n",
                      __func__, s);
            return -RIG_EINVAL;
        }

        char *endptr;
        errno = 0;
        unsigned long val = strtoul(digits, &endptr, 16);

        if (!isxdigit((unsigned char) digits[0]) || errno == ERANGE ||
                endptr != token_end || val > 0xff)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: invalid binary data '%s'\n", __func__, s);
            return -RIG_EINVAL;
        }

        buf[i++] = (unsigned char) val;
        p = token_end;
    }

    return i;
}

// sends whatever is in s -- no additions or changes done
extern int netrigctl_send_raw(RIG *rig, char *s);
/* 0xa4 */
declare_proto_rig(send_raw)
{
    int result;
    int reply_len;
    unsigned char termbyte[1];
    unsigned char *term = NULL;
    unsigned char buf[200];
    unsigned char send[200];
    unsigned char *sendp = (unsigned char *)arg2;
    int arg2_len = strlen(arg2);
    int is_binary = 0;
    int buf_len = sizeof(buf);
    int val = 0;

    if (rig->caps->rig_model == RIG_MODEL_NETRIGCTL)
    {
        char netbuf[1024];
        int retval;
        snprintf(netbuf, sizeof(netbuf) - 1, "\\sendraw %s %s\n", arg2, arg3);
        rig_debug(RIG_DEBUG_ERR, "%s: calling netrigctl\n", __func__);
        retval = RIG_OK;
        return retval;
    }

    if (strcmp(arg1, ";") == 0) { termbyte[0] = ';'; term = termbyte; }
    else if (strcasecmp(arg1, "CR") == 0) { termbyte[0] = 0x0d; term = termbyte; }
    else if (strcasecmp(arg1, "LF") == 0) { termbyte[0] = 0x0a; term = termbyte; }
    else if (strcasecmp(arg1, "ICOM") == 0) { termbyte[0] = 0xfd; term = termbyte; }
    else if (sscanf(arg1, "0x%x", &val) == 1) { termbyte[0] = val; term = termbyte; }
    else if (sscanf(arg1, "%d", &val) == 1)
    {
        if (val < buf_len - 1 && val >= 0)
        {
            // Reserve one byte more to allow padding with null
            buf_len = val + 1;
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: response length %d is larger than maximum of %d bytes",
                      __func__, val, buf_len);
            return -RIG_EINVAL;
        }
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: unknown arg1 val=%s, expected ';', 'CR', 'LF', 'ICOM', 0xFF (hex byte) or "
                  "# of bytes where 0 means no reply and -1 means unknown",
                  __func__, arg1);
        return -RIG_EINVAL;
    }

    if (strncmp(arg2, "0x", 2)  == 0 || arg2[0] == 'x')
    {
        arg2_len = parse_hex(arg2, send, sizeof(send));

        if (arg2_len < 0)
        {
            return arg2_len;
        }

        sendp = send;
        is_binary = 1;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s:\n", __func__);

    result = rig_send_raw(rig, (unsigned char *)sendp, arg2_len, buf, buf_len,
                          term);

    if (result < 0)
    {
        return result;
    }

    reply_len = result;

    if (!is_binary) { buf[buf_len - 1] = 0; }  // null terminate in case it's a string

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg3);
    }

    if (reply_len == 0)
    {
        fprintf(fout, "No answer\n");
    }
    else if (is_binary)
    {
        for (int i = 0; i < reply_len; ++i)
        {
            fprintf(fout, "0x%02x ", buf[i]);
        }

        fprintf(fout, "\n");
    }
    else
    {
        fprintf(fout, "%s\n", buf);
    }

    return RIG_OK;
}

declare_proto_rig(cm108_get_bit)
{
    rig_debug(RIG_DEBUG_TRACE, "%s:\n", __func__);

    int gpio = -1;
    int bit = -1;
    // try GPIO format first
    int n = sscanf(arg1, "GPIO%d", &gpio);

    if (n == 0 || n == EOF)
    {
        n = sscanf(arg1, "%d", &gpio);
    }

    if (n != 1) { return -RIG_EINVAL; }

    int retval = rig_cm108_get_bit(PTTPORT(rig), gpio, &bit);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s\n", __func__, strerror(retval));
        return retval;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: gpio=%d\n", __func__, gpio);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "%s: ", cmd->arg2);
    }

    fprintf(fout, "%d (simulated)\n", 1);


    return RIG_OK;
}

declare_proto_rig(cm108_set_bit)
{
    rig_debug(RIG_DEBUG_TRACE, "%s:\n", __func__);
    int gpio, bit = -1;
    // try GPIO format first
    int n = sscanf(arg1, "GPIO%d", &gpio);

    if (n == 0 || n == EOF)
    {
        n = sscanf(arg1, "%d", &gpio);
    }

    if (n != 1) { return -RIG_EINVAL; }

    n = sscanf(arg2, "%d", &bit);

    if (n != 1) { return -RIG_EINVAL; }

    rig_debug(RIG_DEBUG_TRACE, "%s: set gpio=%d, bit=%d\n", __func__, gpio, bit);
    int retval = rig_cm108_set_bit(PTTPORT(rig), gpio, bit);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s\n", __func__, strerror(retval));
    }

    return retval;
}

declare_proto_rig(get_conf)
{
    int ret;
    rig_debug(RIG_DEBUG_ERR, "%s: \n", __func__);

    if (arg1 == NULL || arg1[0] == '?')
    {
        dumpconf_list(rig, fout);
        debugmsgsave[0] = 0;
        debugmsgsave2[0] = 0;
        return RIG_OK;
    }

    hamlib_token_t mytoken = rig_token_lookup(rig, arg1);

    if (mytoken == 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unknown token '%s' for this rig\n", __func__,
                  arg1);
        ret = -RIG_EINVAL;
    }
    else
    {
        char value[4096]; // no max value known -- should we limit it?
        ret = rig_get_conf2(rig, mytoken, value, sizeof(value));

        if (ret != RIG_OK)
        {
            return ret;
        }

        fprintf(fout, "%s=%s\n", arg1, value);
    }

    return (ret);
}

declare_proto_rig(set_conf)
{
    int ret;
    rig_debug(RIG_DEBUG_TRACE, "%s: called\n", __func__);


    if (arg1[0] == '?')
    {
        dumpconf_list(rig, fout);
        debugmsgsave[0] = 0;
        debugmsgsave2[0] = 0;
        return RIG_OK;
    }

    hamlib_token_t mytoken = rig_token_lookup(rig, arg1);

    if (mytoken == 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unknown token '%s' for this rig\n", __func__,
                  arg1);
        ret = -RIG_EINVAL;
    }
    else
    {
        ret = rig_set_conf(rig, mytoken, arg2);
    }

    return (ret);
}




/* 0xb0 — query streaming capabilities */
declare_proto_rig(stream_caps)
{
    int count;
    int i;

    ENTERFUNC2;

    count = rig_stream_caps_count(rig);

    if (count == 0)
    {
        /* No streaming capabilities */
        RETURNFUNC2(RIG_OK);
    }

    for (i = 0; i < count; i++)
    {
        const struct rig_stream_caps *cap = rig_stream_caps_at(rig, i);
        /* Sized for full effective + native lists. */
        char line[1024];

        if (!cap)
        {
            break;
        }

        if (stream_caps_format_line(cap, 1, line, sizeof(line)) < 0)
        {
            continue;
        }

        fprintf(fout, "%s%c", line, resp_sep);
    }

    RETURNFUNC2(RIG_OK);
}


/* Parse a numeric stream_open key=value into *out, enforcing [min, max].
 * Logs and returns -1 on invalid input. */
static int stream_open_kv_long(const struct hamlib_kv_pair *kv,
                               long min, long max, long *out)
{
    if (parse_long_in_range(kv->value, min, max, out) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid %s '%s'\n",
                  __func__, kv->key, kv->value);
        return -1;
    }

    return 0;
}


/* 0xb1 — open a streaming channel */
/* Optional key=value parameters accepted by \stream_open. -1 means "unset",
 * so the registry default applies; parameters belonging to the stream config
 * itself are written straight into cfg. */
struct stream_open_opts
{
    const char *multicast_spec;
    int ttl;
    int meta_interval;
    int meta_refresh;
    int transport_buffer_ms;
    int transport_buffer_bytes;
    int keepalive_timeout;
};

/* Returns 0, or -1 for an unknown key or invalid value. The argument line has
 * already been consumed, so the caller can simply fail the command. */
static int stream_open_parse_opts(const struct hamlib_kv_pair *kv, int nkv,
                                  struct rig_stream_config *cfg,
                                  struct stream_open_opts *opts)
{
    int i;

    for (i = 0; i < nkv; i++)
    {
        if (strcmp(kv[i].key, "multicast") == 0)
        {
            /* A repeated key replaces the earlier value. The pairs outlive
             * address parsing, and the stream keeps only the parsed address. */
            opts->multicast_spec = kv[i].value;
        }
        else if (strcmp(kv[i].key, "require_native") == 0)
        {
            uint32_t mask;

            /* Comma-separated stage names (FORMAT, RATE, CHANNELS), ALL or
             * NONE. */
            if (stream_native_req_parse(kv[i].value, &mask) < 0)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: invalid require_native '%s'\n",
                          __func__, kv[i].value);
                return -1;
            }

            cfg->require_native = mask;
        }
        else if (strcmp(kv[i].key, "ttl") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 1, 255, &val) < 0)
            {
                return -1;
            }

            opts->ttl = (int)val;
        }
        else if (strcmp(kv[i].key, "metadata_interval") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, 60000, &val) < 0)
            {
                return -1;
            }

            opts->meta_interval = (int)val;
        }
        else if (strcmp(kv[i].key, "keepalive_timeout") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, RIGCTLD_SUBSCRIBE_TIMEOUT_MAX,
                                    &val) < 0
                    || (val != 0 && val < RIGCTLD_SUBSCRIBE_TIMEOUT_MIN))
            {
                return -1;
            }

            opts->keepalive_timeout = (int)val;
        }
        else if (strcmp(kv[i].key, "metadata_refresh") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, 60000, &val) < 0)
            {
                return -1;
            }

            opts->meta_refresh = (int)val;
        }
        else if (strcmp(kv[i].key, "transport_buffer_ms") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, 60000, &val) < 0)
            {
                return -1;
            }

            opts->transport_buffer_ms = (int)val;
        }
        else if (strcmp(kv[i].key, "transport_buffer_bytes") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, RIG_STREAM_TRANSPORT_BUFFER_MAX,
                                    &val) < 0)
            {
                return -1;
            }

            opts->transport_buffer_bytes = (int)val;
        }
        else if (strcmp(kv[i].key, "mtu") == 0)
        {
            long val;

            /* 0 = default; the library clamps to its supported range. */
            if (stream_open_kv_long(&kv[i], 0, 65535, &val) < 0)
            {
                return -1;
            }

            cfg->mtu = (unsigned int)val;
        }
        else if (strcmp(kv[i].key, "channels") == 0)
        {
            long val;

            /* Only the wire limit (uint8 header field) is enforced here;
             * rig_stream_open() validates the count against the caps
             * entry, which for coherent I/Q can exceed stereo. */
            if (stream_open_kv_long(&kv[i], 1, 255, &val) < 0)
            {
                return -1;
            }

            cfg->channels = (int)val;
        }
        else if (strcmp(kv[i].key, "time_stale_coarse") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, 3600000, &val) < 0)
            {
                return -1;
            }

            cfg->time_stale_coarse_ms = (unsigned int)val;
        }
        else if (strcmp(kv[i].key, "time_stale_invalidate") == 0)
        {
            long val;

            if (stream_open_kv_long(&kv[i], 0, 3600000, &val) < 0)
            {
                return -1;
            }

            cfg->time_stale_invalidate_ms = (unsigned int)val;
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR, "%s: unknown param '%s'\n",
                      __func__, kv[i].key);
            return -1;
        }
    }

    return 0;
}


declare_proto_rig(stream_open)
{
    struct rig_stream_config cfg;
    struct sockaddr_storage mcast_addr;
    socklen_t mcast_addrlen;
    rig_stream_t *backend_stream = NULL;
    struct rigctld_stream *stream = NULL;
    int stream_id;
    int udp_sock = -1;
    int udp_port = 0;
    int retval;

    /* Optional key=value parameters; -1 = unset (registry default applies) */
    struct stream_open_opts opts = { NULL, -1, -1, -1, -1, -1, -1 };

    ENTERFUNC2;

    /* Parse text arguments into stream config */
    if (rigctld_stream_config_from_args(arg1, arg2, arg3, &cfg) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid args type=%s format=%s rate=%s\n",
                  __func__, arg1 ? arg1 : "NULL",
                  arg2 ? arg2 : "NULL", arg3 ? arg3 : "NULL");
        RETURNFUNC2(-RIG_EINVAL);
    }

    /* Optional key=value parameters follow the positional arguments */
    if (interactive)
    {
        if (stream_open_parse_opts(prepared->stream_open.pairs,
                                   prepared->stream_open.count,
                                   &cfg, &opts) < 0)
        {
            RETURNFUNC2(-RIG_EINVAL);
        }
    }

    if (opts.multicast_spec)
    {
        if (stream_type_is_tx(cfg.type))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: multicast not supported for TX streams\n",
                      __func__);
            RETURNFUNC2(-RIG_EINVAL);
        }

        if (rigctld_stream_multicast_addr_parse(opts.multicast_spec, &mcast_addr,
                                                &mcast_addrlen) < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: invalid multicast address '%s'\n",
                      __func__, opts.multicast_spec);
            RETURNFUNC2(-RIG_EINVAL);
        }
    }

    /* Allocate stream_id */
    stream_id = rigctld_stream_registry_next_id(&g_stream_registry);

    if (stream_id < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream ID allocation failed\n", __func__);
        RETURNFUNC2(request_failure(-RIG_ENOMEM));
    }

    /* Open backend stream */
    retval = rig_stream_open(rig, &cfg, &backend_stream);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig_stream_open failed: %s\n",
                  __func__, rigerror(retval));
        RETURNFUNC2(retval);
    }

    /* Create UDP socket — multicast or unicast */
    if (opts.multicast_spec)
    {
        int mcast_ttl;

        if (rigctld_stream_registry_multicast_in_use(&g_stream_registry,
                &mcast_addr))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: multicast group:port already in use\n",
                      __func__);
            rig_stream_close(rig, backend_stream);
            RETURNFUNC2(-RIG_EINVAL);
        }

        mcast_ttl = (opts.ttl > 0) ? opts.ttl : g_stream_registry.multicast_ttl;

        if (rigctld_stream_multicast_socket_create(&mcast_addr, mcast_addrlen,
                mcast_ttl, &udp_sock, &udp_port) < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: multicast socket creation failed\n",
                      __func__);
            rig_stream_close(rig, backend_stream);
            RETURNFUNC2(request_failure(-RIG_EIO));
        }

        /* Allocate and populate registry entry */
        stream = rigctld_stream_alloc();

        if (!stream)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: stream alloc failed\n", __func__);
            socket_close(udp_sock);
            rig_stream_close(rig, backend_stream);
            RETURNFUNC2(request_failure(-RIG_ENOMEM));
        }

        stream->multicast = 1;
        stream->multicast_addr = mcast_addr;
        stream->multicast_addr_len = mcast_addrlen;
        stream->multicast_ttl = mcast_ttl;
    }
    else
    {
        /* Unicast: ephemeral port */
        if (rigctld_stream_udp_socket_create(&udp_sock, &udp_port) < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: UDP socket creation failed\n",
                      __func__);
            rig_stream_close(rig, backend_stream);
            RETURNFUNC2(request_failure(-RIG_EIO));
        }

        /* Size the send buffer (RX: server sends) or receive buffer (TX:
         * server receives) from the negotiated rate so a burst of scheduling
         * latency does not overflow the kernel buffer. */
        {
            int fb = rig_stream_format_sample_size(cfg.format);
            fb = (fb > 0 ? fb : 1) * (cfg.channels > 0 ? cfg.channels : 1);
            /* Precedence: \stream_open key > rig conf token > CLI default. */
            unsigned int tok_ms = STATE(rig)->stream_transport_buffer_ms;
            unsigned int tok_bytes = STATE(rig)->stream_transport_buffer_bytes;
            unsigned int dur = (opts.transport_buffer_ms >= 0)
                               ? (unsigned int)opts.transport_buffer_ms
                               : (tok_ms ? tok_ms
                                  : (unsigned int)g_stream_registry.transport_buffer_ms);
            size_t xb = (opts.transport_buffer_bytes >= 0)
                        ? (size_t)opts.transport_buffer_bytes
                        : (tok_bytes ? (size_t)tok_bytes
                           : (size_t)g_stream_registry.transport_buffer_bytes);
            size_t sz = stream_transport_buffer_bytes(cfg.sample_rate, fb, dur, xb);
            int which = stream_type_is_rx(cfg.type) ? SO_SNDBUF : SO_RCVBUF;
            stream_apply_transport_buffer(udp_sock, which, sz);
        }

        stream = rigctld_stream_alloc();

        if (!stream)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: stream alloc failed\n", __func__);
            socket_close(udp_sock);
            rig_stream_close(rig, backend_stream);
            RETURNFUNC2(request_failure(-RIG_ENOMEM));
        }
    }

    stream->stream_id = stream_id;
    stream->type = cfg.type;
    stream->config = cfg;
    stream->backend_stream = backend_stream;
    stream->rig = rig;
    stream->udp_sock = udp_sock;
    stream->udp_port = udp_port;
    stream->client_id = rigctld_client_id_get();
    stream->source_id = (uint16_t)g_stream_registry.source_id;
    /* Precedence: \stream_open key > rig conf token > CLI/registry default. */
    stream->subscribe_timeout_s = (opts.keepalive_timeout > 0)
                                  ? opts.keepalive_timeout
                                  : (STATE(rig)->stream_keepalive_timeout_s
                                     ? (int)STATE(rig)->stream_keepalive_timeout_s
                                     : g_stream_registry.keepalive_timeout_s);
    stream->metadata_interval_ms = (opts.meta_interval > 0)
                                   ? opts.meta_interval
                                   : (STATE(rig)->stream_metadata_interval_ms
                                      ? (int)STATE(rig)->stream_metadata_interval_ms
                                      : g_stream_registry.metadata_interval_ms);
    stream->metadata_refresh_ms = (opts.meta_refresh >= 0)
                                  ? opts.meta_refresh
                                  : (STATE(rig)->stream_metadata_refresh_ms
                                     ? (int)STATE(rig)->stream_metadata_refresh_ms
                                     : g_stream_registry.metadata_refresh_ms);

    /* Anti-hijack token from the system CSPRNG; IP validation is a second
     * factor where the client address is known. */
    stream->subscribe_token = rigctld_stream_generate_token();

    /* The TCP client's address, for subscribe validation. fout may be a
     * buffer rather than the socket, so take it from the connection. */
    {
        struct handle_data *connection = rigctl_connection();

        if (connection && connection->clilen > 0)
        {
            stream->tcp_client_addr = connection->cli_addr;
        }
        else
        {
            /* No connection (e.g. test harness): leave zeroed, skip IP check */
            memset(&stream->tcp_client_addr, 0, sizeof(stream->tcp_client_addr));
        }
    }

    if (rigctld_stream_registry_insert(&g_stream_registry, stream) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: registry insert failed\n", __func__);
        socket_close(udp_sock);
        rig_stream_close(rig, backend_stream);
        rigctld_stream_free(stream);
        RETURNFUNC2(request_failure(-RIG_ENOMEM));
    }

    /* Start feeder thread for RX streams */
    if (rigctld_stream_feeder_start(stream) < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: feeder start failed for stream %d\n",
                  __func__, stream_id);
        rigctld_stream_registry_remove(&g_stream_registry, cfg.type, stream_id);
        socket_close(udp_sock);
        rig_stream_close(rig, backend_stream);
        rigctld_stream_free(stream);
        RETURNFUNC2(request_failure(-RIG_EIO));
    }

    /* Effective, frame-aligned payload the server will packetize with (after
     * the configured MTU is clamped) — the client adopts it so both
     * directions of the path use a consistent datagram size. */
    int max_payload = rig_stream_get_max_payload(backend_stream);

    /* Return stream_id and UDP port to client */
    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "stream_id: %d%c", stream_id, resp_sep);
        fprintf(fout, "source_id: %u%c", stream->source_id, resp_sep);
        fprintf(fout, "udp_port: %d%c", udp_port, resp_sep);
        fprintf(fout, "subscribe_token: %u%c",
                stream->subscribe_token, resp_sep);
        fprintf(fout, "max_payload: %d%c", max_payload, resp_sep);
        /* Server-side conversion stages, comma-separated stage names
         * (RIG_STREAM_CONV_* with the prefix stripped); empty = the
         * backend serves the request natively. */
        {
            char convbuf[64];
            stream_conversions_str(rig_stream_get_conversions(backend_stream),
                                   convbuf, sizeof(convbuf));
            fprintf(fout, "conversions: %s%c", convbuf, resp_sep);
        }

        if (stream->multicast)
        {
            char addr_str[INET6_ADDRSTRLEN];
            getnameinfo((struct sockaddr *)&stream->multicast_addr,
                        stream->multicast_addr_len,
                        addr_str, sizeof(addr_str), NULL, 0,
                        NI_NUMERICHOST);
            fprintf(fout, "multicast: %s%c", addr_str, resp_sep);
        }
    }
    else
    {
        fprintf(fout, "%d%c%u%c%d%c%u%c%d%c", stream_id, resp_sep,
                stream->source_id, resp_sep,
                udp_port, resp_sep,
                stream->subscribe_token, resp_sep,
                max_payload, resp_sep);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: opened stream id=%d type=%s udp_port=%d\n",
              __func__, stream_id, stream_type_name(cfg.type), udp_port);

    RETURNFUNC2(RIG_OK);
}


/* 0xb2 — close a streaming channel */
declare_proto_rig(stream_close)
{
    int stream_id;
    int caller_id;
    int err = -RIG_EINVAL;
    struct rigctld_stream *stream;

    ENTERFUNC2;

    if (!arg1 || sscanf(arg1, "%d", &stream_id) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid stream_id arg '%s'\n",
                  __func__, arg1 ? arg1 : "NULL");
        RETURNFUNC2(-RIG_EINVAL);
    }

    caller_id = rigctld_client_id_get();

    /* Atomically find, check ownership, and remove from registry */
    stream = rigctld_stream_registry_find_remove_by_id(
                 &g_stream_registry, stream_id, caller_id, &err);

    if (!stream)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream_id %d: %s\n",
                  __func__, stream_id,
                  err == -RIG_EACCESS ? "access denied" : "not found");
        RETURNFUNC2(request_failure(err));
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: closing stream id=%d type=%s\n",
              __func__, stream_id, stream_type_name(stream->type));

    rigctld_stream_feeder_stop(stream);
    err = rigctld_stream_cleanup_resources(stream);

    RETURNFUNC2(err);
}


/* Parse a stream_id argument, look up in registry, and verify ownership.
 * On success: returns stream pointer with g_stream_registry LOCKED.
 *             Caller MUST call rigctld_stream_registry_unlock() when done.
 * On failure: returns NULL with lock released; *err set to error code. */
static struct rigctld_stream *lookup_stream_by_arg(const char *arg,
        const char *func_name,
        int *err)
{
    int stream_id;
    int caller_id = rigctld_client_id_get();

    if (!arg || sscanf(arg, "%d", &stream_id) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid stream_id arg '%s'\n",
                  func_name, arg ? arg : "NULL");
        *err = -RIG_EINVAL;
        return NULL;
    }

    rigctld_stream_registry_lock(&g_stream_registry);

    struct rigctld_stream *stream =
        rigctld_stream_registry_find_by_id_unlocked(&g_stream_registry,
            stream_id);

    if (!stream)
    {
        rigctld_stream_registry_unlock(&g_stream_registry);
        rig_debug(RIG_DEBUG_ERR, "%s: stream_id %d not found\n",
                  func_name, stream_id);
        *err = -RIG_EINVAL;
        return NULL;
    }

    if (stream->auto_closed)
    {
        rigctld_stream_registry_unlock(&g_stream_registry);
        rig_debug(RIG_DEBUG_ERR, "%s: stream_id %d was auto-closed\n",
                  func_name, stream_id);
        *err = -RIG_EINVAL;
        return NULL;
    }

    if (stream->client_id != caller_id)
    {
        rigctld_stream_registry_unlock(&g_stream_registry);
        rig_debug(RIG_DEBUG_ERR,
                  "%s: stream %d owned by client %d, caller is %d\n",
                  func_name, stream_id, stream->client_id, caller_id);
        *err = request_failure(-RIG_EACCESS);
        return NULL;
    }

    /* Returns with registry lock HELD — caller must unlock */
    return stream;
}


/* 0xb3 — query stream status */
declare_proto_rig(stream_status)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream)
    {
        RETURNFUNC2(err);
    }

    if (!stream->backend_stream)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream %d has no backend\n",
                  __func__, stream->stream_id);
        rigctld_stream_registry_unlock(&g_stream_registry);
        RETURNFUNC2(request_failure(-RIG_EINTERNAL));
    }

    struct rig_stream_stats stats;

    memset(&stats, 0, sizeof(stats));
    rig_stream_get_stats(rig, stream->backend_stream, &stats);

    struct rig_stream_time_anchor anchor;
    int have_anchor = rig_stream_get_time_anchor(stream->backend_stream,
        &anchor) == RIG_OK;
    int paused = stream->backend_stream->paused;
    int muted = stream->backend_stream->muted;

    /* Snapshot every field printed below while holding the registry lock, then
     * release it before any fprintf() to the client socket. A slow or stalled
     * client must not block other stream commands, feeder self-termination, or
     * registry teardown by holding the global mutex across blocking writes. */
    rig_stream_type_t s_type = stream->type;
    int s_stream_id = stream->stream_id;
    int s_sample_rate = stream->config.sample_rate;
    rig_stream_format_t s_format = stream->config.format;
    int s_channels = stream->config.channels;
    int s_udp_port = stream->udp_port;
    int s_packet_count = stream->packet_count;
    unsigned s_gap_count = (unsigned)stream->gap_count;
    int s_multicast = stream->multicast;
    struct sockaddr_storage s_multicast_addr = stream->multicast_addr;
    socklen_t s_multicast_addr_len = stream->multicast_addr_len;
    int s_multicast_ttl = stream->multicast_ttl;
    int s_conversions = rig_stream_get_conversions(stream->backend_stream);
    char s_convbuf[64];

    stream_conversions_str(s_conversions, s_convbuf, sizeof(s_convbuf));
    uint64_t s_codec_frames = stats.codec_frames;

    rigctld_stream_registry_unlock(&g_stream_registry);

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "type: %s%c", stream_type_name(s_type), resp_sep);
        fprintf(fout, "stream_id: %d%c", s_stream_id, resp_sep);
        fprintf(fout, "sample_rate: %u%c", s_sample_rate, resp_sep);
        fprintf(fout, "format: %s%c", stream_format_name(s_format), resp_sep);
        fprintf(fout, "channels: %d%c", s_channels, resp_sep);
        fprintf(fout, "udp_port: %d%c", s_udp_port, resp_sep);
        fprintf(fout, "paused: %d%c", paused, resp_sep);
        fprintf(fout, "muted: %d%c", muted, resp_sep);
        fprintf(fout, "conversions: %s%c", s_convbuf, resp_sep);
        fprintf(fout, "codec_frames: %llu%c",
                (unsigned long long)s_codec_frames, resp_sep);
        fprintf(fout, "packet_count: %d%c", s_packet_count, resp_sep);
        fprintf(fout, "gap_count: %u%c", s_gap_count, resp_sep);
        fprintf(fout, "overruns: %u%c", stats.overruns, resp_sep);
        fprintf(fout, "underruns: %u%c", stats.underruns, resp_sep);
        fprintf(fout, "backend_gaps: %u%c", stats.gaps, resp_sep);
        fprintf(fout, "backend_gaps_unknown: %u%c", stats.gaps_unknown, resp_sep);
        fprintf(fout, "link_loss: %u%c", stats.link_loss, resp_sep);
        fprintf(fout, "tx_late: %u%c", stats.tx_late, resp_sep);
        fprintf(fout, "dropped_samples_gap: %llu%c",
                (unsigned long long)stats.dropped_samples_gap, resp_sep);
        fprintf(fout, "dropped_samples_overrun: %llu%c",
                (unsigned long long)stats.dropped_samples_overrun, resp_sep);
        fprintf(fout, "dropped_samples_link: %llu%c",
                (unsigned long long)stats.dropped_samples_link, resp_sep);
        fprintf(fout, "concealed_samples_gap: %llu%c",
                (unsigned long long)stats.concealed_samples_gap, resp_sep);
        fprintf(fout, "concealed_samples_overrun: %llu%c",
                (unsigned long long)stats.concealed_samples_overrun, resp_sep);
        /* NONE while the source is healthy, else why it died. */
        fprintf(fout, "fail_reason: %s%c",
                rig_strcommreason(stats.fail_reason), resp_sep);

        if (have_anchor)
        {
            fprintf(fout, "time_anchor_index: %llu%c",
                    (unsigned long long)anchor.sample_index, resp_sep);
            fprintf(fout, "time_anchor_seconds: %lld%c",
                    (long long)anchor.seconds, resp_sep);
            fprintf(fout, "time_source: %u%c", anchor.source, resp_sep);
            fprintf(fout, "time_flags: 0x%02x%c", anchor.flags, resp_sep);
            fprintf(fout, "time_accuracy: %u%c", anchor.accuracy, resp_sep);
        }

        if (s_multicast)
        {
            char addr_str[INET6_ADDRSTRLEN];
            getnameinfo((struct sockaddr *)&s_multicast_addr,
                        s_multicast_addr_len,
                        addr_str, sizeof(addr_str), NULL, 0,
                        NI_NUMERICHOST);
            fprintf(fout, "multicast: %s%c", addr_str, resp_sep);
            fprintf(fout, "ttl: %d%c", s_multicast_ttl, resp_sep);
        }
    }
    else
    {
        fprintf(fout,
                "%s%c%d%c%u%c%s%c%d%c%d%c%d%c%d%c%d%c%u%c%u%c%u%c%u%c%u%c%u%c%u%c%llu%c%llu%c%llu%c%s%c%llu%c%llu%c%llu%c%s%c",
                stream_type_name(s_type), resp_sep,
                s_stream_id, resp_sep,
                s_sample_rate, resp_sep,
                stream_format_name(s_format), resp_sep,
                s_channels, resp_sep,
                s_udp_port, resp_sep,
                paused, resp_sep,
                muted, resp_sep,
                s_packet_count, resp_sep,
                s_gap_count, resp_sep,
                stats.overruns, resp_sep,
                stats.underruns, resp_sep,
                stats.gaps, resp_sep,
                stats.gaps_unknown, resp_sep,
                stats.link_loss, resp_sep,
                stats.tx_late, resp_sep,
                (unsigned long long)stats.dropped_samples_gap, resp_sep,
                (unsigned long long)stats.dropped_samples_overrun, resp_sep,
                (unsigned long long)stats.dropped_samples_link, resp_sep,
                s_convbuf, resp_sep,
                (unsigned long long)s_codec_frames, resp_sep,
                (unsigned long long)stats.concealed_samples_gap, resp_sep,
                (unsigned long long)stats.concealed_samples_overrun, resp_sep,
                rig_strcommreason(stats.fail_reason), resp_sep);
    }

    RETURNFUNC2(RIG_OK);
}


/* 0xb4 — pause a stream */
declare_proto_rig(stream_pause)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;
    int retval;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    /* Keep the registry-owned handle pinned until the public API has entered
     * and released its internal stream-lifetime guard. */
    retval = rig_stream_pause(rig, stream->backend_stream);
    rigctld_stream_registry_unlock(&g_stream_registry);
    RETURNFUNC2(retval);
}


/* 0xb5 — resume a stream */
declare_proto_rig(stream_resume)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;
    int retval;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    retval = rig_stream_resume(rig, stream->backend_stream);
    rigctld_stream_registry_unlock(&g_stream_registry);
    RETURNFUNC2(retval);
}


/* 0xb6 — mute a stream */
declare_proto_rig(stream_mute)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;
    int retval;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    retval = rig_stream_mute(rig, stream->backend_stream);
    rigctld_stream_registry_unlock(&g_stream_registry);
    RETURNFUNC2(retval);
}


/* 0xb7 — unmute a stream */
declare_proto_rig(stream_unmute)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;
    int retval;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    retval = rig_stream_unmute(rig, stream->backend_stream);
    rigctld_stream_registry_unlock(&g_stream_registry);
    RETURNFUNC2(retval);
}


/* 0xb8 — get current metadata for a stream */
declare_proto_rig(stream_metadata_read)
{
    struct rigctld_stream *stream;
    struct rig_stream_metadata meta;
    int err = -RIG_EINVAL;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    memset(&meta, 0, sizeof(meta));
    int retval = rig_stream_read_metadata(rig,
                                          stream->backend_stream,
                                          &meta);

    rigctld_stream_registry_unlock(&g_stream_registry);

    if (retval != RIG_OK)
    {
        RETURNFUNC2(retval);
    }

    if ((interactive && prompt) || (interactive && !prompt && ext_resp))
    {
        fprintf(fout, "center_freq: %.0f%c", meta.center_freq, resp_sep);
        fprintf(fout, "vfo_freq: %.0f%c", meta.vfo_freq, resp_sep);
        fprintf(fout, "vfo_id: %d%c", meta.vfo_id, resp_sep);
        fprintf(fout, "ptt: %d%c", meta.ptt, resp_sep);
        fprintf(fout, "field_mask: %u%c", meta.field_mask, resp_sep);
        fprintf(fout, "sample_index: %" PRIu64 "%c", meta.sample_index, resp_sep);
    }
    else
    {
        fprintf(fout, "%.0f%c%.0f%c%d%c%d%c%" PRIu32 "%c%" PRIu64 "%c",
                meta.center_freq, resp_sep,
                meta.vfo_freq, resp_sep,
                meta.vfo_id, resp_sep,
                meta.ptt, resp_sep,
                meta.field_mask, resp_sep,
                meta.sample_index, resp_sep);
    }

    RETURNFUNC2(RIG_OK);
}


/* 0xb9 — flush a stream's ring buffer */
declare_proto_rig(stream_drain)
{
    struct rigctld_stream *stream;
    int err = -RIG_EINVAL;
    int retval;

    ENTERFUNC2;

    stream = lookup_stream_by_arg(arg1, __func__, &err);

    if (!stream) { RETURNFUNC2(err); }

    /* The TCP command can arrive before the last UDP audio packet. It
     * cannot declare a boundary in the feeder's conversion segment. */
    retval = stream_drain_passive(rig, stream->backend_stream, 1000);
    rigctld_stream_registry_unlock(&g_stream_registry);
    RETURNFUNC2(retval);
}


/* 0xba — list all active streams */
declare_proto_rig(stream_list)
{
    /* Snapshot of per-stream data gathered under lock */
    struct stream_list_entry
    {
        int stream_id;
        unsigned int source_id;
        rig_stream_type_t type;
        rig_stream_format_t format;
        unsigned int sample_rate;
        int channels;
        int udp_port;
        int paused;
        int muted;
        int owner;          /* 1 if caller owns this stream */
        int conversions;    /* RIG_STREAM_CONV_* stages, 0 = native */
        uint64_t codec_frames;  /* whole codec frames produced (0 = raw) */
    };

    struct stream_list_entry entries[RIG_STREAM_TYPE_COUNT * RIGCTLD_MAX_STREAMS];
    int count = 0;
    rig_stream_type_t type;
    int i;
    int caller_id = rigctld_client_id_get();

    ENTERFUNC2;

    /* Gather data under lock.
     * The registry lock held during iteration prevents concurrent removal,
     * making per-stream lock unnecessary for read-only field access
     * (paused, muted, backend_stream pointer). */
    pthread_mutex_lock(&g_stream_registry.lock);

    for (type = 0; type < RIG_STREAM_TYPE_COUNT; type++)
    {
        for (i = 0; i < RIGCTLD_MAX_STREAMS; i++)
        {
            struct rigctld_stream *s = g_stream_registry.streams[type][i];

            if (!s || !s->backend_stream)
            {
                continue;
            }

            entries[count].stream_id = s->stream_id;
            entries[count].source_id = s->source_id;
            entries[count].type = s->type;
            entries[count].format = s->config.format;
            entries[count].sample_rate = s->config.sample_rate;
            entries[count].channels = s->config.channels;
            entries[count].owner = (s->client_id == caller_id) ? 1 : 0;
            entries[count].udp_port = entries[count].owner ? s->udp_port : 0;
            entries[count].paused = s->backend_stream->paused;
            entries[count].muted = s->backend_stream->muted;
            entries[count].conversions =
                rig_stream_get_conversions(s->backend_stream);
            {
                struct rig_stream_stats lst;
                memset(&lst, 0, sizeof(lst));
                rig_stream_get_stats(s->rig, s->backend_stream, &lst);
                entries[count].codec_frames = lst.codec_frames;
            }
            count++;
        }
    }

    pthread_mutex_unlock(&g_stream_registry.lock);

    /* Print after releasing lock */
    for (i = 0; i < count; i++)
    {
        if (i > 0)
        {
            fprintf(fout, "%c", resp_sep);  /* Blank line separator */
        }

        if ((interactive && prompt)
                || (interactive && !prompt && ext_resp))
        {
            fprintf(fout, "stream_id: %d%c",
                    entries[i].stream_id, resp_sep);
            fprintf(fout, "source_id: %u%c",
                    entries[i].source_id, resp_sep);
            fprintf(fout, "type: %s%c",
                    stream_type_name(entries[i].type), resp_sep);
            fprintf(fout, "format: %s%c",
                    stream_format_name(entries[i].format), resp_sep);
            fprintf(fout, "sample_rate: %u%c",
                    entries[i].sample_rate, resp_sep);
            fprintf(fout, "channels: %d%c",
                    entries[i].channels, resp_sep);
            fprintf(fout, "udp_port: %d%c",
                    entries[i].udp_port, resp_sep);
            fprintf(fout, "paused: %d%c",
                    entries[i].paused, resp_sep);
            fprintf(fout, "muted: %d%c",
                    entries[i].muted, resp_sep);
            fprintf(fout, "owner: %d%c",
                    entries[i].owner, resp_sep);
            {
                char convbuf[64];
                stream_conversions_str(entries[i].conversions,
                                       convbuf, sizeof(convbuf));
                fprintf(fout, "conversions: %s%c", convbuf, resp_sep);
            }
            fprintf(fout, "codec_frames: %llu%c",
                    (unsigned long long)entries[i].codec_frames, resp_sep);
        }
        else
        {
            char convbuf[64];

            stream_conversions_str(entries[i].conversions,
                                   convbuf, sizeof(convbuf));
            fprintf(fout, "%d%c%u%c%s%c%s%c%u%c%d%c%d%c%d%c%d%c%d%c%s%c%llu%c",
                    entries[i].stream_id, resp_sep,
                    entries[i].source_id, resp_sep,
                    stream_type_name(entries[i].type), resp_sep,
                    stream_format_name(entries[i].format), resp_sep,
                    entries[i].sample_rate, resp_sep,
                    entries[i].channels, resp_sep,
                    entries[i].udp_port, resp_sep,
                    entries[i].paused, resp_sep,
                    entries[i].muted, resp_sep,
                    entries[i].owner, resp_sep,
                    convbuf, resp_sep,
                    (unsigned long long)entries[i].codec_frames, resp_sep);
        }
    }

    RETURNFUNC2(RIG_OK);
}
