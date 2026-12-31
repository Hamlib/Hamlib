/*
 * rigctld.c - (C) Stephane Fillod 2000-2011
 *             (C) Nate Bargmann 2008,2010,2011,2012,2013
 *             (C) The Hamlib Group 2012
 *
 * This program test/control a radio using Hamlib.
 * It takes commands from network connection.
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
/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "hamlib/config.h"

#ifdef WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>

#include <getopt.h>

#include <sys/types.h>          /* See NOTES */

#ifdef HAVE_NETINET_IN_H
#  include <netinet/in.h>
#endif

#ifdef HAVE_SYS_SELECT_H
#  include <sys/select.h>
#endif

#ifdef HAVE_SYS_SOCKET_H
#  include <sys/socket.h>
#elif HAVE_WS2TCPIP_H
#  include <ws2tcpip.h>
#  include <fcntl.h>
#  if defined(HAVE_WSPIAPI_H)
#    include <wspiapi.h>
#  endif
#endif

#ifdef HAVE_NETDB_H
#  include <netdb.h>
#endif

#include <pthread.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "misc.h"
#include "network.h"

#include "rigctl_parse.h"
#include "stream_proto.h"
#include "rigctld_stream.h"
#include "rigctld_client.h"
#include "daemon_client.h"
#include "dnssd_announce.h"
#include "rig_tests.h"
#include "riglist.h"
#include "token.h"

/*
 * Reminder: when adding long options,
 *      keep up to date SHORT_OPTIONS, usage()'s output and man page. thanks.
 * TODO: add an option to read from a file
 */
#define SHORT_OPTIONS "m:r:p:d:P:D:s:S:c:T:t:N:C:W:w:x:lLuovhVZRA:bM:G:"
static struct option long_options[] =
{
    {"model",           1, 0, 'm'},
    {"rig-file",        1, 0, 'r'},
    {"ptt-file",        1, 0, 'p'},
    {"dcd-file",        1, 0, 'd'},
    {"ptt-type",        1, 0, 'P'},
    {"dcd-type",        1, 0, 'D'},
    {"serial-speed",    1, 0, 's'},
    {"separator",       1, 0, 'S'},
    {"civaddr",         1, 0, 'c'},
    {"listen-addr",     1, 0, 'T'},
    {"port",            1, 0, 't'},
    {"max-clients",     1, 0, 'N'},
    {"set-conf",        1, 0, 'C'},
    {"list",            0, 0, 'l'},
    {"show-conf",       0, 0, 'L'},
    {"dump-caps",       0, 0, 'u'},
    {"vfo",             0, 0, 'o'},
    {"verbose",         0, 0, 'v'},
    {"help",            0, 0, 'h'},
    {"version",         0, 0, 'V'},
    {"twiddle_timeout", 1, 0, 'W'},
    {"twiddle_rit",     1, 0, 'w'},
    {"uplink",          1, 0, 'x'},
    {"debug-time-stamps", 0, 0, 'Z'},
    {"password",        1, 0, 'A'},
    {"rigctld-idle",    0, 0, 'R'},
    {"bind-all",        0, 0, 'b'},
    {"stream-metadata-interval", 1, 0, 'M'},
    {"stream-metadata-refresh",  1, 0, 1003},
    {"stream-transport-buffer-ms",        1, 0, 1004},
    {"stream-transport-buffer-bytes",     1, 0, 1005},
    {"stream-multicast-ttl",     1, 0, 'G'},
    {"stream-time-stale-coarse",     1, 0, 1001},
    {"stream-time-stale-invalidate", 1, 0, 1002},
    {"stream-source-id",             1, 0, 1006},
    {"stream-keepalive-timeout",     1, 0, 1007},
    {"announce",                     2, 0, 1008},
    {0, 0, 0, 0}
};


/*
 * Prototypes
 */
void *handle_socket(void *arg);
static void usage(FILE *fout);
static void short_usage(FILE *fout);

static struct rigctld_client_pool client_pool;
static HAMLIB_ATOMIC int next_client_id =
    1;  /* Monotonically increasing client ID */
static struct daemon_client_tracker client_tracker =
    DAEMON_CLIENT_TRACKER_INITIALIZER;

static RIG *my_rig;             /* handle to rig (instance) */
static int verbose = RIG_DEBUG_NONE;

#ifdef HAVE_SIG_ATOMIC_T
static sig_atomic_t volatile ctrl_c = 0;
#else
static int volatile ctrl_c = 0;
#endif

const char *portno = "4532";
const char *src_addr = NULL; /* INADDR_ANY */
char resp_sep = '\n';
extern int lock_mode;
extern powerstat_t rig_powerstat;
static int rigctld_idle =
    0; // if true then rig will close when no clients are connected
static int skip_open = 0;
static int bind_all = 0;

#define MAXCONFLEN 2048


void mutex_rigctld(int lock)
{
    static pthread_mutex_t client_lock = PTHREAD_MUTEX_INITIALIZER;

    if (lock)
    {
        pthread_mutex_lock(&client_lock);
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock engaged\n", __func__);
    }
    else
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: client lock disengaged\n", __func__);
        pthread_mutex_unlock(&client_lock);
    }

}


/* The daemon registry owns feeder threads that retain rig_stream_t handles.
 * They must be gone before rig_close() invalidates the rig's stream state. */
static int rigctld_close_rig(void)
{
    int retcode;

    rigctld_stream_registry_close_all(&g_stream_registry);
    retcode = rig_close(my_rig);
    return retcode;
}

#ifdef WIN32
static BOOL WINAPI CtrlHandler(DWORD fdwCtrlType)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    switch (fdwCtrlType)
    {
    case CTRL_C_EVENT:
    case CTRL_CLOSE_EVENT:
        ctrl_c = 1;
        return TRUE;

    default:
        return FALSE;
    }
}
#else
static void signal_handler(int sig)
{
    switch (sig)
    {
    case SIGINT:
    case SIGTERM:
        fprintf(stderr, "\nTerminating application, caught signal %d\n", sig);
        // Close stdin to stop reading input
        fclose(stdin);
        ctrl_c = 1;
        break;

    default:
        /* do nothing */
        break;
    }
}
#endif

static void handle_error(enum rig_debug_level_e lvl, const char *msg)
{
    int e;
#ifdef __MINGW32__
    LPVOID lpMsgBuf;

    lpMsgBuf = (LPVOID)"Unknown error";
    e = WSAGetLastError();

    if (FormatMessage(FORMAT_MESSAGE_ALLOCATE_BUFFER
                      | FORMAT_MESSAGE_FROM_SYSTEM
                      | FORMAT_MESSAGE_IGNORE_INSERTS,
                      NULL, e,
                      MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                      // Default language
                      (LPTSTR)&lpMsgBuf, 0, NULL))
    {

        rig_debug(lvl, "%s: Network error %d: %s\n", msg, e, (char *)lpMsgBuf);
        LocalFree(lpMsgBuf);
    }
    else
    {
        rig_debug(lvl, "%s: Network error %d\n", msg, e);
    }

#else
    e = errno;
    rig_debug(lvl, "%s: Network error %d: %s\n", msg, e, strerror(e));
#endif
}

/* The "streams" value of the announcement: each type the rig serves. */
static int announce_streams(RIG *rig, char *value, size_t size)
{
    const char *names[RIG_STREAM_TYPE_COUNT];
    int caps_count = rig_stream_caps_count(rig);
    int count = 0;
    int type;

    for (type = 0; type < RIG_STREAM_TYPE_COUNT; type++)
    {
        int i;

        for (i = 0; i < caps_count; i++)
        {
            const struct rig_stream_caps *caps = rig_stream_caps_at(rig, i);

            if (caps && caps->type == (rig_stream_type_t) type)
            {
                names[count++] = stream_type_name(caps->type);
                break;
            }
        }
    }

    return dnssd_announce_streams(value, size, names, count);
}


int main(int argc, char *argv[])
{
    rig_model_t my_model = RIG_MODEL_DUMMY;

    int retcode;        /* generic return code from functions */

    int show_conf = 0;
    int dump_caps_opt = 0;
    const char *rig_file = NULL, *ptt_file = NULL, *dcd_file = NULL;
    ptt_type_t ptt_type = RIG_PTT_NONE;
    int ptt_type_set = 0;
    dcd_type_t dcd_type = RIG_DCD_NONE;
    int serial_rate = 0;
    const char *civaddr = NULL;   /* NULL means no need to set conf */
    char conf_parms[MAXCONFLEN] = "";

    struct addrinfo hints, *result, *saved_result;
    int sock_listen;
    int announce_requested = 0;
    const char *announce_name = NULL;
    struct dnssd_announce *announce = NULL;
//    int reuseaddr = 1;
    int twiddle_timeout = 0;
    int twiddle_rit = 0;
    int uplink = 0;
    int stream_metadata_interval = RIGCTLD_METADATA_INTERVAL_DEFAULT;
    int stream_metadata_refresh = RIGCTLD_METADATA_REFRESH_DEFAULT;
    int stream_transport_buffer_ms = RIG_STREAM_TRANSPORT_BUFFER_DURATION_MS;
    int stream_transport_buffer_bytes = 0;   /* 0 = derive from rate */
    int stream_multicast_ttl = 1;
    int stream_time_stale_coarse = 0;      /* 0 = built-in default */
    int stream_time_stale_invalidate = 0;  /* 0 = built-in default */
    int stream_source_id = -2;
    int stream_keepalive_timeout = RIGCTLD_SUBSCRIBE_TIMEOUT_DEFAULT;
    char host[NI_MAXHOST];
    char serv[NI_MAXSERV];
    char rigstartup[1024];
    char vbuf[1024];
#if HAVE_SIGACTION
    struct sigaction act;
#endif

    pthread_t thread;
    pthread_attr_t attr;
    int vfo_mode = 0; /* vfo_mode=0 means target VFO is current VFO */
    extern int is_rigctld;

    is_rigctld = 1;

    int err = setvbuf(stderr, vbuf, _IOFBF, sizeof(vbuf));

    if (err) { rig_debug(RIG_DEBUG_ERR, "%s: setvbuf err=%s\n", __func__, strerror(err)); }

    rig_set_debug(verbose);

    while (1)
    {
        int c;
        int option_index = 0;
        char dummy[2];

        c = getopt_long(argc,
                        argv,
                        SHORT_OPTIONS,
                        long_options,
                        &option_index);

        if (c == -1)
        {
            break;
        }

        switch (c)
        {
        case 'h':
            usage(stdout);
            exit(0);

        case 'V':
            printf("rigctld %s\n", hamlib_version2);
            exit(0);

        case 'R':
            rigctld_idle = 1;
            break;

        case 'b':
            bind_all = 1;
            break;

        case 'A':
        {
            char secret[HAMLIB_SECRET_LENGTH + 1];
            int retval = rigctld_password_configure(optarg, secret);

            rigctl_wipe_password(optarg);

            if (retval != RIG_OK)
            {
                fprintf(stderr, "password must contain 1 to 64 bytes\n");
                exit(1);
            }

            printf("Secret key: %s\n", secret);
            break;
        }

        case 'M':
            stream_metadata_interval = atoi(optarg);

            if (stream_metadata_interval < RIGCTLD_METADATA_INTERVAL_MIN
                    || stream_metadata_interval > RIGCTLD_METADATA_INTERVAL_MAX)
            {
                fprintf(stderr,
                        "metadata interval must be %d-%d ms\n",
                        RIGCTLD_METADATA_INTERVAL_MIN,
                        RIGCTLD_METADATA_INTERVAL_MAX);
                exit(1);
            }

            break;

        case 'G':
            stream_multicast_ttl = atoi(optarg);

            if (stream_multicast_ttl < 1 || stream_multicast_ttl > 255)
            {
                fprintf(stderr,
                        "multicast TTL must be 1-255\n");
                exit(1);
            }

            break;

        case 1001:
            stream_time_stale_coarse = atoi(optarg);

            if (stream_time_stale_coarse < 0)
            {
                fprintf(stderr, "stream-time-stale-coarse must be >= 0\n");
                exit(1);
            }

            break;

        case 1002:
            stream_time_stale_invalidate = atoi(optarg);

            if (stream_time_stale_invalidate < 0)
            {
                fprintf(stderr,
                        "stream-time-stale-invalidate must be >= 0\n");
                exit(1);
            }

            break;

        case 1003:
            stream_metadata_refresh = atoi(optarg);

            if (stream_metadata_refresh < 0)
            {
                fprintf(stderr,
                        "stream-metadata-refresh must be >= 0 (0 = every packet)\n");
                exit(1);
            }

            break;

        case 1004:
            stream_transport_buffer_ms = atoi(optarg);

            if (stream_transport_buffer_ms < 0)
            {
                fprintf(stderr, "stream-transport-buffer-ms must be >= 0\n");
                exit(1);
            }

            break;

        case 1005:
            stream_transport_buffer_bytes = atoi(optarg);

            if (stream_transport_buffer_bytes < 0)
            {
                fprintf(stderr, "stream-transport-buffer-bytes must be >= 0 (0 = derive)\n");
                exit(1);
            }

            break;

        case 1006:
            stream_source_id = atoi(optarg);

            if (stream_source_id < -1 || stream_source_id > 65535)
            {
                fprintf(stderr,
                        "stream-source-id must be -1-65535 (-1 = derive, 0 = unset)\n");
                exit(1);
            }

            break;

        case 1007:
            stream_keepalive_timeout = atoi(optarg);

            if (stream_keepalive_timeout < RIGCTLD_SUBSCRIBE_TIMEOUT_MIN
                    || stream_keepalive_timeout > RIGCTLD_SUBSCRIBE_TIMEOUT_MAX)
            {
                fprintf(stderr, "stream-keepalive-timeout must be %d-%d seconds\n",
                        RIGCTLD_SUBSCRIBE_TIMEOUT_MIN, RIGCTLD_SUBSCRIBE_TIMEOUT_MAX);
                exit(1);
            }

            break;

        case 'm':
            my_model = atoi(optarg);
            break;

        case 'r':
            rig_file = optarg;
            break;

        case 'p':
            ptt_file = optarg;
            break;

        case 'd':
            dcd_file = optarg;
            break;

        case 'P':
            if (!strcmp(optarg, "RIG"))
            {
                ptt_type = RIG_PTT_RIG;
            }
            else if (!strcmp(optarg, "DTR"))
            {
                ptt_type = RIG_PTT_SERIAL_DTR;
            }
            else if (!strcmp(optarg, "RTS"))
            {
                ptt_type = RIG_PTT_SERIAL_RTS;
            }
            else if (!strcmp(optarg, "PARALLEL"))
            {
                ptt_type = RIG_PTT_PARALLEL;
            }
            else if (!strcmp(optarg, "CM108"))
            {
                ptt_type = RIG_PTT_CM108;
            }
            else if (!strcmp(optarg, "GPIO"))
            {
                ptt_type = RIG_PTT_GPIO;
            }
            else if (!strcmp(optarg, "GPION"))
            {
                ptt_type = RIG_PTT_GPION;
            }
            else if (!strcmp(optarg, "NONE"))
            {
                ptt_type = RIG_PTT_NONE;
            }
            else
            {
                fprintf(stderr, "Unrecognised PTT type '%s'\n", optarg);
                exit(2);
            }

            ptt_type_set = 1;
            break;

        case 'D':
            if (!strcmp(optarg, "RIG"))
            {
                dcd_type = RIG_DCD_RIG;
            }
            else if (!strcmp(optarg, "DSR"))
            {
                dcd_type = RIG_DCD_SERIAL_DSR;
            }
            else if (!strcmp(optarg, "CTS"))
            {
                dcd_type = RIG_DCD_SERIAL_CTS;
            }
            else if (!strcmp(optarg, "CD"))
            {
                dcd_type = RIG_DCD_SERIAL_CAR;
            }
            else if (!strcmp(optarg, "PARALLEL"))
            {
                dcd_type = RIG_DCD_PARALLEL;
            }
            else if (!strcmp(optarg, "CM108"))
            {
                dcd_type = RIG_DCD_CM108;
            }
            else if (!strcmp(optarg, "GPIO"))
            {
                dcd_type = RIG_DCD_GPIO;
            }
            else if (!strcmp(optarg, "GPION"))
            {
                dcd_type = RIG_DCD_GPION;
            }
            else if (!strcmp(optarg, "NONE"))
            {
                dcd_type = RIG_DCD_NONE;
            }
            else
            {
                puts("Unrecognised DCD type, using NONE");
                dcd_type = RIG_DCD_NONE;
            }

            break;

        case 'c':
            civaddr = optarg;
            break;

        case 'S':
            resp_sep = *optarg;
            rig_debug(RIG_DEBUG_VERBOSE, "%s: resp_sep=%c\n", __func__, resp_sep);
            break;

        case 's':
            if (sscanf(optarg, "%d%1s", &serial_rate, dummy) != 1)
            {
                fprintf(stderr, "Invalid baud rate of %s\n", optarg);
                exit(1);
            }

            break;

        case 'C':
            if (strcmp(optarg, "auto_power_on=0") == 0)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: skipping rig_open\n", __func__);
                skip_open = 1;
            }
            else
            {

                if (*conf_parms != '\0')
                {
                    strcat(conf_parms, ",");
                }

                if (strlen(conf_parms) + strlen(optarg) > MAXCONFLEN - 24)
                {
                    printf("Length of conf_parms exceeds internal maximum of %d\n",
                           MAXCONFLEN - 24);
                    return 1;
                }

                strncat(conf_parms, optarg, MAXCONFLEN - strlen(conf_parms) - 1);
            }

            break;

        case 't':
            portno = optarg;
            break;

        case 'T':
            src_addr = optarg;
            break;

        case 'N':
            if (daemon_client_limit_parse(optarg, &client_tracker.limit) != 0)
            {
                fprintf(stderr, "Invalid maximum client count: %s\n", optarg);
                exit(1);
            }

            break;

        case 'o':
            vfo_mode++;
            //rig_debug(RIG_DEBUG_ERR, "%s: #0 vfo_mode=%d\n", __func__, vfo_mode);
            break;

        case 'v':
            verbose++;
            rig_set_debug(verbose);
            break;

        case 'L':
            show_conf++;
            break;

        case 'l':
            list_models();
            exit(0);

        case 'u':
            dump_caps_opt++;
            break;

        case 'W':
            twiddle_timeout = atoi(optarg);
            fprintf(stderr,
                    "twiddle_timeout is deprecated...use e.g. --set-conf=twiddle_timeout=5\n");
            break;

        case 'w':
            twiddle_rit = atoi(optarg);
            fprintf(stderr,
                    "twiddle_rit is deprecated...use e.g. --set-conf=twiddle_rit=1\n");
            break;


        case 'x':
            uplink = atoi(optarg);
            break;


        case 'Z':
            rig_set_debug_time_stamp(1);
            break;

        case 1008:
            announce_requested = 1;
            announce_name = optarg;     /* NULL without =NAME */
            break;

        default:
            /* unknown getopt option */
            short_usage(stderr);
            exit(1);
        }
    }

    /* getopt takes an optional argument only when it is attached with = */
    if (announce_requested && !announce_name && optind < argc)
    {
        fprintf(stderr, "rigctld: --announce: \"%s\" is not taken as the name, "
                "write --announce=%s\n", argv[optind], argv[optind]);
        fflush(stderr);     /* rigctld buffers it */
    }

#if 0

    if (!vfo_mode)
    {
        printf("Recommend using --vfo switch for rigctld if client supports it\n");
        printf("rigctl and netrigctl will automatically detect vfo mode\n");
    }

#endif

    {
        char startup_prefix[sizeof(rigstartup)];

        SNPRINTF(startup_prefix, sizeof(startup_prefix), "%s(%d) Startup:",
                 __FILE__, __LINE__);
        rigctl_format_startup_args(rigstartup, sizeof(rigstartup),
                                   startup_prefix, argc, argv);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", rigstartup);

    rig_debug(RIG_DEBUG_VERBOSE, "rigctld %s\n", hamlib_version2);
    rig_debug(RIG_DEBUG_VERBOSE, "%s",
              "Report bugs to <hamlib-developer@lists.sourceforge.net>\n\n");
    rig_debug(RIG_DEBUG_VERBOSE, "Max# of rigctld client services=%u\n",
              client_tracker.limit);

    my_rig = rig_init(my_model);

    if (!my_rig)
    {
        fprintf(stderr,
                "Unknown rig num %u, or initialization error.\n",
                my_model);

        fprintf(stderr, "Please check with --list option.\n");
        exit(2);
    }

    if (ptt_type_set)
    {
        PTTPORT(my_rig)->type.ptt = ptt_type;
    }

    const char *token = strtok(conf_parms, ",");
    struct rig_state *rs = STATE(my_rig);

    while (token)
    {
        char mytoken[100], myvalue[100];
        hamlib_token_t lookup;
        sscanf(token, "%99[^=]=%99s", mytoken, myvalue);
        //printf("mytoken=%s,myvalue=%s\n",mytoken, myvalue);
        lookup = rig_token_lookup(my_rig, mytoken);

        if (lookup == 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: no such token as '%s'\n", __func__, mytoken);
            token = strtok(NULL, ",");
            continue;
        }

        retcode = rig_set_conf(my_rig, lookup, myvalue);

        if (retcode != RIG_OK)
        {
            fprintf(stderr, "Config parameter error: %s\n", rigerror(retcode));
            exit(2);
        }

        token = strtok(NULL, ",");

        if (lookup == TOK_PTT_TYPE)
        {
            ptt_type_set = 1;
        }
    }

    if (rig_file)
    {
        rig_set_conf(my_rig, TOK_PATHNAME, rig_file);
    }

    rs->twiddle_timeout = twiddle_timeout;
    rs->twiddle_rit = twiddle_rit;
    rs->uplink = uplink;
    rig_debug(RIG_DEBUG_TRACE, "%s: twiddle=%d, uplink=%d, twiddle_rit=%d\n",
              __func__,
              rs->twiddle_timeout, rs->uplink, rs->twiddle_rit);

    if (dcd_type != RIG_DCD_NONE)
    {
        DCDPORT(my_rig)->type.dcd = dcd_type;
    }

    if (ptt_file)
    {
        strncpy(PTTPORT(my_rig)->pathname, ptt_file, HAMLIB_FILPATHLEN - 1);

        // default to RTS when ptt_type is not specified
        if (!ptt_type_set)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: defaulting to RTS PTT\n", __func__);
            PTTPORT(my_rig)->type.ptt = RIG_PTT_SERIAL_RTS;
        }
    }

    if (dcd_file)
    {
        strncpy(DCDPORT(my_rig)->pathname, dcd_file, HAMLIB_FILPATHLEN - 1);
    }

    /* FIXME: bound checking and port type == serial */
    if (serial_rate != 0)
    {
        RIGPORT(my_rig)->parm.serial.rate = serial_rate;
    }

    if (civaddr)
    {
        rig_set_conf(my_rig, rig_token_lookup(my_rig, "civaddr"), civaddr);
    }

    /*
     * print out conf parameters
     */
    if (show_conf)
    {
        rig_token_foreach(my_rig, print_conf_list, (rig_ptr_t)my_rig);

        if (rig_file == NULL)
        {
            fflush(stdout);
            exit(0);
        }
    }

    /*
     * print out conf parameters, and exits immediately
     * We may be interested only in only caps, and rig_open may fail.
     */
    if (dump_caps_opt)
    {
        dumpcaps(my_rig, stdout);
        rig_cleanup(my_rig); /* if you care about memory */
        exit(0);
    }

    /* attempt to open rig to check early for issues */
    if (skip_open)
    {
        retcode = RIG_OK;
    }
    else
    {
        retcode = rig_open(my_rig);
    }

    if (retcode != RIG_OK)
    {
        fprintf(stderr, "rig_open: error = %s %s %s \n", rigerror(retcode), rig_file,
                strerror(errno));
        // continue even if opening the rig fails, because it may be powered off
    }
    else if (!skip_open)
    {
        mutex_rigctld(1);
        rigctl_refresh_powerstat(my_rig);
        mutex_rigctld(0);
    }

    if (verbose > RIG_DEBUG_ERR)
    {
        printf("Opened rig model %u, '%s'\n",
               my_rig->caps->rig_model,
               my_rig->caps->model_name);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "Backend version: %s, Status: %s\n",
              my_rig->caps->version, rig_strstatus(my_rig->caps->status));

    rigctld_client_id_init();
    rigctld_stream_registry_init(&g_stream_registry);
    g_stream_registry.metadata_interval_ms = stream_metadata_interval;
    g_stream_registry.metadata_refresh_ms = stream_metadata_refresh;
    g_stream_registry.transport_buffer_ms = stream_transport_buffer_ms;
    g_stream_registry.transport_buffer_bytes = stream_transport_buffer_bytes;
    g_stream_registry.multicast_ttl = stream_multicast_ttl;
    g_stream_registry.keepalive_timeout_s = stream_keepalive_timeout;

    /* Stream source ID ladder: rig conf token > CLI flag > derivation from
     * static configuration. The effective value is stamped on every stream
     * packet and reported by \stream_open and \stream_list. */
    if (stream_source_id != -2 && STATE(my_rig)->stream_source_id < 0)
    {
        STATE(my_rig)->stream_source_id = stream_source_id;
    }

    if (STATE(my_rig)->stream_source_id >= 0)
    {
        g_stream_registry.source_id = STATE(my_rig)->stream_source_id;
    }
    else
    {
        char hostname[256] = "";
        gethostname(hostname, sizeof(hostname) - 1);
        g_stream_registry.source_id = stream_source_id_derive(
                                          hostname, atoi(portno),
                                          (int)my_rig->caps->rig_model,
                                          RIGPORT(my_rig)->pathname);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "Stream source ID: %d\n",
              g_stream_registry.source_id);

    /* Rig-level staleness-watchdog defaults; per-stream \stream_open
     * key=value overrides take precedence (resolved at stream open). */
    STATE(my_rig)->stream_time_stale_coarse_ms =
        (unsigned int)stream_time_stale_coarse;
    STATE(my_rig)->stream_time_stale_invalidate_ms =
        (unsigned int)stream_time_stale_invalidate;

    // Normally we keep the rig open to speed up the 1st client connect
    // But some rigs like the FT-736 have to lock the rig for CAT control
    // So they need to release the rig when no clients are connected
    if (rigctld_idle)
    {
        rigctld_close_rig();

        if (verbose > RIG_DEBUG_ERR)
        {
            printf("Closed rig model %u, '%s - will reopen for clients'\n",
                   my_rig->caps->rig_model,
                   my_rig->caps->model_name);
        }
    }

#ifdef __MINGW32__
#  ifndef SO_OPENTYPE
#    define SO_OPENTYPE     0x7008
#  endif
#  ifndef SO_SYNCHRONOUS_NONALERT
#    define SO_SYNCHRONOUS_NONALERT 0x20
#  endif
#  ifndef INVALID_SOCKET
#    define INVALID_SOCKET -1
#  endif

    WSADATA wsadata;

    if (WSAStartup(MAKEWORD(1, 1), &wsadata) == SOCKET_ERROR)
    {
        fprintf(stderr, "WSAStartup socket error\n");
        exit(1);
    }

    {
        int sockopt = SO_SYNCHRONOUS_NONALERT;
        setsockopt(INVALID_SOCKET, SOL_SOCKET, SO_OPENTYPE, (char *)&sockopt,
                   sizeof(sockopt));
    }

#endif

    /*
     * Prepare listening socket
     */
    memset(&hints, 0, sizeof(struct addrinfo));
    hints.ai_family = AF_UNSPEC;    /* Allow IPv4 or IPv6 */
    hints.ai_socktype = SOCK_STREAM;/* TCP socket */
    hints.ai_flags = AI_PASSIVE;    /* For wildcard IP address */
    hints.ai_protocol = 0;          /* Any protocol */

    retcode = getaddrinfo(src_addr, portno, &hints, &result);

    if (retcode == 0 && result->ai_family == AF_INET6)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: Using IPV6\n", __func__);
    }
    else if (retcode == 0)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: Using IPV4\n", __func__);
    }
    else
    {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(retcode));
        exit(1);
    }

    saved_result = result;

    do
    {
        sock_listen = socket(result->ai_family,
                             result->ai_socktype,
                             result->ai_protocol);

        if (sock_listen < 0)
        {
            handle_error(RIG_DEBUG_ERR, "socket");
            freeaddrinfo(saved_result);     /* No longer needed */
            exit(1);
        }

        const int optval = 1;
#ifdef __MINGW32__

        if (setsockopt(sock_listen, SOL_SOCKET, SO_REUSEADDR, (PCHAR)&optval,
                       sizeof(optval)) < 0)
#else
        if (setsockopt(sock_listen, SOL_SOCKET, SO_REUSEADDR, &optval,
                       sizeof(optval)) < 0)
#endif
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error enabling UDP address reuse: %s\n", __func__,
                      strerror(errno));
        }

        // Windows does not have SO_REUSEPORT. However, SO_REUSEADDR works in a similar way.
#if defined(SO_REUSEPORT)

        if (setsockopt(sock_listen, SOL_SOCKET, SO_REUSEPORT, &optval,
                       sizeof(optval)) < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: error enabling UDP port reuse: %s\n", __func__,
                      strerror(errno));
        }

#endif


#if 0

        if (setsockopt(sock_listen,
                       SOL_SOCKET,
                       SO_REUSEADDR,
                       (char *)&reuseaddr,
                       sizeof(reuseaddr))
                < 0)
        {

            handle_error(RIG_DEBUG_ERR, "setsockopt");
            freeaddrinfo(saved_result);     /* No longer needed */
            exit(1);
        }

#endif

#ifdef IPV6_V6ONLY

        if (AF_INET6 == result->ai_family)
        {
            /* allow IPv4 mapped to IPv6 clients Windows and BSD default
               this to 1 (i.e. disallowed) and we prefer it off */
            int sockopt = 0;

            if (setsockopt(sock_listen,
                           IPPROTO_IPV6,
                           IPV6_V6ONLY,
                           (char *)&sockopt,
                           sizeof(sockopt))
                    < 0)
            {

                handle_error(RIG_DEBUG_ERR, "setsockopt");
                freeaddrinfo(saved_result);     /* No longer needed */
                exit(1);
            }
        }

#endif

        int retval = bind(sock_listen, result->ai_addr, result->ai_addrlen);

        if (retval == 0)
        {
            break;
        }

        {
            rig_debug(RIG_DEBUG_ERR, "%s: bind: %s\n", __func__, strerror(errno));
        }

        if (bind_all)
        {
            handle_error(RIG_DEBUG_WARN, "binding failed (trying next interface)");
        }
        else
        {
            handle_error(RIG_DEBUG_WARN, "binding failed");
        }

        rigctld_socket_close(sock_listen);
    }
    while (bind_all && ((result = result->ai_next) != NULL));

    freeaddrinfo(saved_result);     /* No longer needed */

    if (NULL == result)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: bind error - no available interface\n", __func__);
        exit(1);
    }

    if (listen(sock_listen, SOMAXCONN) < 0)
    {
        handle_error(RIG_DEBUG_ERR, "listening");
        exit(1);
    }

    if (announce_requested)
    {
        char streams[64];
        struct dnssd_announce_request request =
        {
            .type = DNSSD_ANNOUNCE_TYPE_RIGCTLD,
            .name = announce_name,
            .device_key = "rig",
            .mfg_name = my_rig->caps->mfg_name,
            .model_name = my_rig->caps->model_name,
            .model = my_rig->caps->rig_model,
            .host = NULL,
            .sock_listen = sock_listen,
            .password = rigctld_password_is_enabled()
        };
        char message[DNSSD_ANNOUNCE_MSG_MAX];

        /* a radio that is not open yet has not said what it serves */
        if (STATE(my_rig)->comm_state != 0
                && announce_streams(my_rig, streams, sizeof(streams)) == 0)
        {
            request.streams = streams;
        }

        if (dnssd_announce_start(&request, &announce, message,
                                 sizeof(message)) == DNSSD_ANNOUNCE_STARTED)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "rigctld: --announce: %s\n", message);
        }
        else
        {
            fprintf(stderr, "rigctld: --announce: %s\n", message);
            fflush(stderr);     /* rigctld buffers it */
        }
    }

#if HAVE_SIGACTION

#ifdef SIGPIPE
    /* Ignore SIGPIPE as we will handle it at the write()/send() calls
       that will consequently fail with EPIPE. All child threads will
       inherit this disposition which is what we want. */
    memset(&act, 0, sizeof act);
    act.sa_handler = SIG_IGN;
    act.sa_flags = SA_RESTART;

    if (sigaction(SIGPIPE, &act, NULL))
    {
        handle_error(RIG_DEBUG_ERR, "sigaction SIGPIPE");
    }

#endif

#ifdef SIGINT
    memset(&act, 0, sizeof act);
    act.sa_handler = signal_handler;

    if (sigaction(SIGINT, &act, NULL))
    {
        handle_error(RIG_DEBUG_ERR, "sigaction SIGINT");
    }

#endif
#ifdef SIGTERM
    memset(&act, 0, sizeof act);
    act.sa_handler = signal_handler;

    if (sigaction(SIGTERM, &act, NULL))
    {
        handle_error(RIG_DEBUG_ERR, "sigaction SIGTERM");
    }

#endif
#elif defined (WIN32)

    if (!SetConsoleCtrlHandler(CtrlHandler, TRUE))
    {
        handle_error(RIG_DEBUG_ERR, "SetConsoleCtrlHandler");
    }

#elif HAVE_SIGNAL
#ifdef SIGPIPE

    if (SIG_ERR == signal(SIGPIPE, SIG_IGN))
    {
        handle_error(RIG_DEBUG_ERR, "signal SIGPIPE");
    }

#endif
#ifdef SIGINT

    if (SIG_ERR == signal(SIGINT, signal_handler))
    {
        handle_error(RIG_DEBUG_ERR, "signal SIGINT");
    }

#endif
#ifdef SIGTERM

    if (SIG_ERR == signal(SIGTERM, signal_handler))
    {
        handle_error(RIG_DEBUG_ERR, "signal SIGTERM");
    }

#endif
#endif

    rigctl_parse_init();

    retcode = pthread_attr_init(&attr);

    if (retcode != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "pthread_attr_init: %s\n", strerror(retcode));
        exit(1);
    }

    retcode = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    if (retcode != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "pthread_attr_setdetachstate: %s\n",
                  strerror(retcode));
        pthread_attr_destroy(&attr);
        exit(1);
    }

    retcode = rigctld_client_pool_init(&client_pool, &client_tracker,
                                       rigctld_password_is_enabled()
                                       ? RIGCTLD_AUTH_TIMEOUT_SECONDS * 1000U
                                       : 0);

    if (retcode != RIG_OK)
    {
        fprintf(stderr, "Unable to initialize client registry\n");
        pthread_attr_destroy(&attr);
        exit(1);
    }

    /*
     * main loop accepting connections
     */
    rig_debug(RIG_DEBUG_TRACE, "%s: rigctld listening on port %s\n", __func__,
              portno);

    do
    {
        fd_set set;
        struct timeval timeout;

        /* use select to allow for periodic checks for CTRL+C */
        FD_ZERO(&set);
        FD_SET(sock_listen, &set);
        timeout.tv_sec = 5;
        timeout.tv_usec = 0;
        retcode = select(sock_listen + 1, &set, NULL, NULL, &timeout);

        if (retcode == -1)
        {
            int errno_stored = errno;
            rig_debug(RIG_DEBUG_ERR, "%s: select() failed: %s\n", __func__,
                      strerror(errno_stored));

            if (ctrl_c)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: ctrl_c when retcode==-1\n", __func__);
                break;
            }

            if (errno == EINTR)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: ignoring interrupted system call\n",
                          __func__);
                //retcode = 0; // not used?
            }
        }
        else if (retcode == 0)
        {
            if (ctrl_c)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: ctrl_c when retcode==0\n", __func__);
                break;
            }
        }
        else
        {
            struct handle_data *arg;
            struct sockaddr_storage cli_addr;
            socklen_t clilen = sizeof(cli_addr);
            int client_sock;

            client_sock = accept(sock_listen,
                                 (struct sockaddr *)&cli_addr,
                                 &clilen);

            if (client_sock < 0)
            {
                handle_error(RIG_DEBUG_ERR, "accept");
                break;
            }

            arg = calloc(1, sizeof(struct handle_data));

            if (!arg)
            {
                rig_debug(RIG_DEBUG_ERR, "calloc: %s\n", strerror(errno));
#ifdef __MINGW32__
                closesocket(client_sock);
#else
                close(client_sock);
#endif
                continue;
            }

            if (rigctld_password_is_enabled()) { arg->use_password = 1; }

            arg->rig = my_rig;
            arg->sock = client_sock;
            arg->cli_addr = cli_addr;
            arg->clilen = clilen;
            arg->vfo_mode = vfo_mode;

            if ((retcode = getnameinfo((struct sockaddr const *)&cli_addr,
                                       clilen,
                                       host,
                                       sizeof(host),
                                       serv,
                                       sizeof(serv),
                                       NI_NUMERICHOST | NI_NUMERICSERV))
                    < 0)
            {
                rig_debug(RIG_DEBUG_WARN,
                          "Peer lookup error: %s",
                          gai_strerror(retcode));
            }

            arg->client_pool = &client_pool;
            arg->client_slot = rigctld_client_reserve(&client_pool, arg->sock,
                arg->use_password);

            if (!arg->client_slot)
            {
                rig_debug(RIG_DEBUG_WARN,
                          "Client limit of %u reached; closing connection\n",
                          client_tracker.limit);
                rigctld_socket_close(arg->sock);
                free(arg);
                continue;
            }

            arg->client_id = next_client_id++;

            rig_debug(RIG_DEBUG_VERBOSE,
                      "Connection opened from %s:%s (client %d)\n",
                      host, serv, arg->client_id);

            retcode = pthread_create(&thread, &attr, handle_socket, arg);

            if (retcode != 0)
            {
                rig_debug(RIG_DEBUG_ERR, "pthread_create: %s\n", strerror(retcode));
                rigctld_client_detach_socket(&client_pool,
                                                    arg->client_slot);
                rigctld_socket_close(arg->sock);
                rigctld_client_release(&client_pool, arg->client_slot);
                free(arg);
                continue;
            }

        }
    }
    while (!ctrl_c);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: while loop done\n", __func__);
    pthread_attr_destroy(&attr);

    unsigned int clients = rigctld_client_count(&client_pool);

    if (clients)
    {
        rig_debug(RIG_DEBUG_WARN, "%u outstanding client(s)\n", clients);
    }

    dnssd_announce_stop(announce);
    rigctld_socket_close(sock_listen);
    rigctld_client_pool_stop(&client_pool);

    mutex_rigctld(1);
    rigctld_close_rig();
    mutex_rigctld(0);

    rigctld_client_pool_destroy(&client_pool);
    rigctld_stream_registry_destroy(&g_stream_registry);
    rig_cleanup(my_rig); /* if you care about memory */

#ifdef __MINGW32__
    WSACleanup();
#endif

    return 0;
}

static FILE *get_fsockout(struct handle_data *handle_data_arg)
{
#ifdef __MINGW32__
    /* Reuse the osfhandle get_fsockin() already opened on this socket instead of
     * opening a second one -- see struct handle_data's own sock_osfhandle comment
     * for why (this used to double-open, and handle_exit's fclose() calls on the
     * two independently-wrapped handles then double-closed the same underlying
     * Windows handle). get_fsockin() is always called before get_fsockout() in
     * handle_socket(), so sock_osfhandle is already set by the time we get here.
     */
    return _fdopen(handle_data_arg->sock_osfhandle, "wb");
#else
    return daemon_client_fdopen_dup(handle_data_arg->sock, "wb");
#endif
}

static FILE *get_fsockin(struct handle_data *handle_data_arg)
{
#ifdef __MINGW32__
    handle_data_arg->sock_osfhandle = _open_osfhandle(handle_data_arg->sock, _O_RDONLY);

    if (handle_data_arg->sock_osfhandle == -1)
    {
        rig_debug(RIG_DEBUG_ERR, "_open_osfhandle error: %s\n", strerror(errno));
        return NULL;
    }

    return _fdopen(handle_data_arg->sock_osfhandle,  "rb");
#else
    return daemon_client_fdopen_dup(handle_data_arg->sock, "rb");
#endif
}

static void close_idle_rig(void *data)
{
    (void)data;

    mutex_rigctld(1);
    rigctld_close_rig();
    mutex_rigctld(0);
}

/*
 * This is the function run by the threads
 */
void *handle_socket(void *arg)
{
    struct handle_data *handle_data_arg = (struct handle_data *)arg;
    FILE *fsockin = NULL;
    FILE *fsockout = NULL;
    int retcode = RIG_OK;
    char host[NI_MAXHOST];
    char serv[NI_MAXSERV];
    char send_cmd_term = '\r';  /* send_cmd termination char */
    int ext_resp = 0;
    char my_resp_sep = resp_sep;  // Separator for this connection, initial default
    struct timespec powerstat_check_time;
    int auth_timeout_active = handle_data_arg->use_password;
    int powerstat_refreshed = 0;
    int my_client_id = handle_data_arg->client_id;
    int my_client_slot = handle_data_arg->client_slot;
    unsigned int clients;

    if (rigctld_socket_set_timeouts(handle_data_arg->sock,
                                    auth_timeout_active
                                    ? RIGCTLD_AUTH_TIMEOUT_SECONDS : 0,
                                    RIGCTLD_SEND_TIMEOUT_SECONDS) != RIG_OK)
    {
        goto handle_exit;
    }

    fsockin = get_fsockin(handle_data_arg);

    if (!fsockin)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: fdopen(0x%d) in: %s\n", __func__,
                  handle_data_arg->sock,
                  strerror(errno));
        goto handle_exit;
    }

    fsockout = get_fsockout(handle_data_arg);

    if (!fsockout)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: fdopen out: %s\n", __func__, strerror(errno));
        fclose(fsockin);
        fsockin = NULL;

        goto handle_exit;
    }

    retcode = pthread_setspecific(thread_data_key, arg);

    if (0 != retcode)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Could not set thread data\n", __func__);
        goto handle_exit;
    }

    rigctld_client_id_set(my_client_id);

    if (!handle_data_arg->use_password)
    {
        mutex_rigctld(1);
        rigctl_refresh_powerstat(my_rig);
        mutex_rigctld(0);
        powerstat_refreshed = 1;
    }

    elapsed_ms(&powerstat_check_time, HAMLIB_ELAPSED_SET);

    do
    {
        struct rigctld_reply reply;
        int reply_status;

        rig_debug(RIG_DEBUG_TRACE, "%s: doing rigctl_parse vfo_mode=%d, secure=%d\n",
                  __func__, handle_data_arg->vfo_mode,
                  handle_data_arg->use_password);

        if (rigctld_reply_open(&reply, fsockout) != RIG_OK)
        {
            break;
        }

        /* The reply is prepared while rigctl_parse() holds the rig lock and
         * sent once it has released it, so a client that has stopped reading
         * stalls only its own thread. A command that prompts for more input
         * flushes the reply so far through handle_data.reply. */
        handle_data_arg->reply = &reply;
        retcode = rigctl_parse(handle_data_arg->rig, fsockin, reply.stream, NULL, 0,
                               mutex_rigctld, 1, 0,
                               &handle_data_arg->vfo_mode, send_cmd_term,
                               &ext_resp, &my_resp_sep,
                               handle_data_arg->use_password);
        handle_data_arg->reply = NULL;
        reply_status = rigctld_reply_send(&reply);

        if (retcode != 0)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: rigctl_parse retcode=%d\n", __func__,
                      retcode);
        }

        if (auth_timeout_active && handle_data_arg->is_passwordOK)
        {
            if (rigctld_socket_set_timeouts(handle_data_arg->sock, 0,
                                            RIGCTLD_SEND_TIMEOUT_SECONDS) != RIG_OK)
            {
                break;
            }

            auth_timeout_active = 0;

            if (!powerstat_refreshed)
            {
                mutex_rigctld(1);
                rigctl_refresh_powerstat(my_rig);
                mutex_rigctld(0);
                powerstat_refreshed = 1;
            }
        }
        else if (!auth_timeout_active && handle_data_arg->use_password
                 && !handle_data_arg->is_passwordOK)
        {
            powerstat_refreshed = 0;

            if (rigctld_socket_set_timeouts(handle_data_arg->sock,
                                            RIGCTLD_AUTH_TIMEOUT_SECONDS,
                                            RIGCTLD_SEND_TIMEOUT_SECONDS) != RIG_OK)
            {
                break;
            }

            auth_timeout_active = 1;
        }

        if (handle_data_arg->auth_failures >= RIGCTLD_MAX_AUTH_FAILURES)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: authentication failure limit reached\n",
                      __func__);
            break;
        }

        // If we get a timeout, the rig might be powered off
        // Update our power status in case power gets turned off
        // Check power status if rig is powered off, but not more often than once per second
        if ((!handle_data_arg->use_password || handle_data_arg->is_passwordOK)
                && my_rig->caps->get_powerstat
                && (retcode == -RIG_ETIMEOUT || retcode == -RIG_EPOWER))
        {
            int powerstat_checked = 0;
            int powerstat_retcode = RIG_OK;
            powerstat_t powerstat = RIG_POWER_OFF;

            mutex_rigctld(1);

            if (STATE(my_rig)->comm_state != 0
                    && (retcode == -RIG_ETIMEOUT
                        || (retcode == -RIG_EPOWER
                            && elapsed_ms(&powerstat_check_time,
                                          HAMLIB_ELAPSED_GET) >= 1000)))
            {
                powerstat_retcode = rigctl_refresh_powerstat(my_rig);
                powerstat = rig_powerstat;
                powerstat_checked = 1;
            }

            mutex_rigctld(0);

            if (powerstat_checked)
            {
                if (powerstat_retcode == RIG_OK
                        && (powerstat == RIG_POWER_OFF
                            || powerstat == RIG_POWER_STANDBY))
                {
                    retcode = -RIG_EPOWER;
                }

                elapsed_ms(&powerstat_check_time, HAMLIB_ELAPSED_SET);
            }
        }

        // A hard error that rigctl_parse() traced to the request or to its
        // own stream setup has been reported to the client; the rig is fine,
        // so keep it open for the other clients and keep serving this one.
        if (retcode < 0 && !RIG_IS_SOFT_ERRCODE(retcode)
                && handle_data_arg->request_failed)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: request failed with %d; rig stays open\n",
                      __func__, retcode);
            retcode = RIG_OK;
        }

        // if we get a hard error from the rig we try to reopen it
        // this should cover short dropouts that can occur
        if ((!handle_data_arg->use_password || handle_data_arg->is_passwordOK)
                && rigctld_rig_failed(retcode, handle_data_arg->request_failed))
        {
            int retry = 3;
            int rig_opened;
            rig_debug(RIG_DEBUG_ERR, "%s: i/o error\n", __func__);

            do
            {
                int reopen_attempted = 0;

                mutex_rigctld(1);
                retcode = rigctld_close_rig();
                mutex_rigctld(0);
                rig_debug(RIG_DEBUG_ERR, "%s: rig_close retcode=%d\n", __func__, retcode);

                hl_usleep(1000 * 1000);

                mutex_rigctld(1);

                if (STATE(my_rig)->comm_state == 0)
                {
                    reopen_attempted = 1;
                    retcode = rig_open(my_rig);

                    if (retcode == RIG_OK)
                    {
                        rigctl_refresh_powerstat(my_rig);
                    }

                }

                rig_opened = STATE(my_rig)->comm_state != 0;
                mutex_rigctld(0);

                if (reopen_attempted)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: rig_open retcode=%d, opened=%d\n",
                              __func__, retcode, rig_opened);
                }
            }
            while (!ctrl_c && !rig_opened && retry-- > 0
                    && retcode != RIG_OK);
        }

        /* The client stopped reading or went away. Its command's result has
         * been handled above for the shared rig; now close this connection. */
        if (reply_status != RIG_OK)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: write to client failed, closing connection\n",
                      __func__);
            break;
        }
    }
    while (!ctrl_c && (retcode == RIG_OK || RIG_IS_SOFT_ERRCODE(retcode)));

    if ((retcode = getnameinfo((struct sockaddr const *)&handle_data_arg->cli_addr,
                               handle_data_arg->clilen,
                               host,
                               sizeof(host),
                               serv,
                               sizeof(serv),
                               NI_NUMERICHOST | NI_NUMERICSERV))
            < 0)
    {

        rig_debug(RIG_DEBUG_WARN, "Peer lookup error: %s", gai_strerror(retcode));
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "Connection closed from %s:%s\n",
              host,
              serv);

handle_exit:
    mutex_rigctld(1);
    rigctld_stream_registry_close_by_client(&g_stream_registry, my_client_id);
    mutex_rigctld(0);
    rigctld_client_detach_socket(&client_pool,
                                 handle_data_arg->client_slot);

#ifdef __MINGW32__
    /* fsockin/fsockout share one CRT fd wrapping handle_data_arg->sock (see
     * get_fsockin()/get_fsockout()) -- closing it via either FILE*'s fclose()
     * already releases the underlying Windows handle. A prior closesocket() call
     * here, plus fclose()-ing BOTH streams, each independently closed the same
     * handle again, fatal on Windows (CloseHandle() on an already-closed handle,
     * unlike POSIX's harmless EBADF on a redundant close()). fclose() only the
     * one that's actually set; the other's now-detached FILE* is simply
     * abandoned rather than closed a second time.
     */
    if (fsockin) { fclose(fsockin); }
    else if (fsockout) { fclose(fsockout); }
#else
    if (fsockin) { fclose(fsockin); }

    if (fsockout) { fclose(fsockout); }
#endif

// for everybody else we close the handle after fclose
#ifndef __MINGW32__
    /* Each stream closed its own dup; the accepted descriptor is closed here,
     * exactly once. */
    retcode = close(handle_data_arg->sock);

    if (retcode != 0) { rig_debug(RIG_DEBUG_ERR, "%s: close(handle_data_arg->sock) %s\n", __func__, strerror(errno)); }

#endif

    pthread_setspecific(thread_data_key,
                        NULL);      // Tell pthreads we're done with the data
    free(arg);
    clients = rigctld_client_release_last(&client_pool,
                                          my_client_slot,
                                          rigctld_idle ? close_idle_rig : NULL,
                                          my_rig);

    if (rigctld_idle && clients == 0 && verbose > RIG_DEBUG_ERR)
    {
        printf("Closed rig.  Will reopen for new clients\n");
    }
    else if (rigctld_idle && clients > 0)
    {
        printf("%u client%s still connected so rig remains open\n", clients,
               clients > 1 ? "s" : "");
    }

    return NULL;
}


static void usage(FILE *fout)
{
    fprintf(fout, "Usage: rigctld [OPTION]...\n"
                  "Daemon serving COMMANDs to a connected radio transceiver or receiver.\n\n");


    fprintf(fout,
            "  -m, --model=ID                select radio model number. See model list (-l)\n"
            "  -r, --rig-file=DEVICE         set device of the radio to operate on\n"
            "  -p, --ptt-file=DEVICE         set device of the PTT device to operate on\n"
            "  -d, --dcd-file=DEVICE         set device of the DCD device to operate on\n"
            "  -P, --ptt-type=TYPE           set type of the PTT device to operate on\n"
            "  -D, --dcd-type=TYPE           set type of the DCD device to operate on\n"
            "  -s, --serial-speed=BAUD       set serial speed of the serial port\n"
            "  -c, --civaddr=ID              set CI-V address, decimal (for Icom rigs only)\n"
            "  -t, --port=NUM                set TCP listening port, default %s\n"
            "  -N, --max-clients=NUM         set maximum concurrent clients, default %u\n"
            "  -S, --separator=CHAR          set char as rigctld response separator, default is \\n\n"
            "  -T, --listen-addr=IPADDR      set listening IP address, default ANY\n"
            "  -C, --set-conf=PARM=VAL[,...] set config parameters\n"
            "  -L, --show-conf               list all config parameters\n"
            "  -l, --list                    list all model numbers and exit\n"
            "  -u, --dump-caps               dump capabilities and exit\n"
            "  -o, --vfo                     do not default to VFO_CURR, require extra vfo arg\n"
            "  -v, --verbose                 set verbose mode, cumulative (-v to -vvvvv)\n"
            "  -W, --twiddle_timeout=SECONDS timeout after detecting vfo manual change\n"
            "  -w, --twiddle_rit=SECONDS     suppress VFOB getfreq so RIT can be twiddled\n"
            "  -x, --uplink=OPTION           set uplink get_freq ignore, option 1=Sub, 2=Main\n"
            "  -Z, --debug-time-stamps       enable time stamps for debug messages\n"
            "  -A, --password=PASSWORD       require a 1 to 64 byte password\n"
            "  -R, --rigctld-idle            make rigctld close the rig when no clients are connected\n"
            "  -b, --bind-all                make rigctld bind to first network device available\n"
            "  -M, --stream-metadata-interval=MS\n"
            "                                metadata interval in ms (%d-%d, default %d)\n"
            "      --stream-metadata-refresh=MS\n"
            "                                unconditional metadata refresh in ms of\n"
            "                                stream data (default %d; 0 = every packet)\n"
            "      --stream-transport-buffer-ms=MS    UDP socket buffer as ms of stream data\n"
            "                                (default %d; sized from the stream rate)\n"
            "      --stream-transport-buffer-bytes=N  UDP socket buffer size override in bytes\n"
            "                                (0 = derive from rate)\n"
            "  -G, --stream-multicast-ttl=N  multicast TTL / hop limit (1-255, default 1)\n"
            "      --stream-keepalive-timeout=S\n"
            "                                seconds of stream silence before a client is\n"
            "                                dropped; raise it on a lossy link\n"
            "      --stream-source-id=N      stream source ID stamped on every stream\n"
            "                                packet (0-65535; -1 = derive from static\n"
            "                                configuration, the default; 0 = unset)\n"
            "      --announce[=NAME]         announce the daemon on the local network by\n"
            "                                DNS-SD (Bonjour, Avahi, Windows); NAME\n"
            "                                replaces the default name \"<model> (<host>)\"\n"
            "  -h, --help                    display this help and exit\n"
            "  -V, --version                 output version information and exit\n\n",
            portno,
            DAEMON_DEFAULT_MAX_CLIENTS,
            RIGCTLD_METADATA_INTERVAL_MIN,
            RIGCTLD_METADATA_INTERVAL_MAX,
            RIGCTLD_METADATA_INTERVAL_DEFAULT,
            RIGCTLD_METADATA_REFRESH_DEFAULT,
            RIG_STREAM_TRANSPORT_BUFFER_DURATION_MS);

    usage_rig(fout);
}


static void short_usage(FILE *fout)
{
    fprintf(fout, "Usage: rigctld [OPTION]... [-m ID] [-r DEVICE] [-s BAUD]\n");
    fprintf(fout,
            "Daemon serving COMMANDs to a connected radio transceiver or receiver.\n\n");
    fprintf(fout, "Type: rigctld --help for extended usage.\n");
}
