/*
 *  Hamlib Interface - API header
 *  Copyright (c) 2000-2003 by Frank Singleton
 *  Copyright (c) 2000-2012 by Stephane Fillod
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
/* SPDX-License-Identifier: LGPL-2.1-or-later */

#ifndef _RIG_H
#define _RIG_H 1

// as of 2023-11-23 rig_caps is no longer constant
// this #define allows clients to test which declaration to use for backwards compatibility
// As of 2025-01-03 removing this -- fldigi was the only one that got it right
// riglist_foreach is now constant again but others are not
// #define RIGCAPS_NOT_CONST 1

#define BUILTINFUNC 0

// Our shared secret password 
#define HAMLIB_SECRET_LENGTH 32

#if defined(__GNUC__) || defined(__clang__)
#define HAMLIB_DEPTH_LOAD(r) __atomic_load_n(&STATE(r)->depth, __ATOMIC_RELAXED)
#else
#define HAMLIB_DEPTH_LOAD(r) (STATE(r)->depth)
#endif
#define HAMLIB_TRACE rig_debug(RIG_DEBUG_TRACE, "%s%s(%d) trace\n", hl_stars(HAMLIB_DEPTH_LOAD(rig)), __FILE__, __LINE__)
#define __FILENAME__ (strrchr(__FILE__, '/') ? strrchr(__FILE__, '/') + 1 : __FILE__)

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <inttypes.h>
#include <time.h>

// to stop warnings about including winsock2.h before windows.h
#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#else
//#include <sys/socket.h> // doesn't seem we need this
#include <netinet/in.h>
//#include <arpa/inet.h>
#endif

// mingw64 still shows __TIMESIZE != 64
// need to do more testing
#if 0
#if __TIMESIZE != 64
#warning TIMESIZE != 64 -- Please report your OS system to hamlib-developer@lists.sourceforge.net
#endif
#endif

// For MSVC install the NUGet pthread package
#if defined(_MSC_VER)
#define HAVE_STRUCT_TIMESPEC
#endif

/* Cross-thread stream counters require C11 atomics for correct
 * read-modify-write semantics. HAMLIB_ATOMIC expands to _Atomic in C;
 * no atomic struct members are exposed to C++ translation units. SWIG parses
 * this header but is not a C compiler, so it takes the empty definition (no
 * public struct uses HAMLIB_ATOMIC — only the internal src/stream*.h do). */
#if defined(__cplusplus) || defined(SWIG)
#define HAMLIB_ATOMIC
#else
#if defined(__STDC_NO_ATOMICS__) || \
    !defined(__STDC_VERSION__) || __STDC_VERSION__ < 201112L
#error "Hamlib requires a C11 compiler with atomics (<stdatomic.h>)"
#endif
#include <stdatomic.h>
#define HAMLIB_ATOMIC _Atomic
#endif

/* Rig list is in a separate file so as not to mess up w/ this one */
#include <hamlib/riglist.h>
//#include <hamlib/config.h>

/* Define macros for handling attributes, if the compiler implements them
 *   Should be available in c23-capable compilers, or c++11 ones
 */
// From ISO/IEC 9899:202y n3301 working draft
#ifndef __has_c_attribute
#define __has_c_attribute(x) 0
#endif

// Macro to mark fallthrough as OK
// Squelch warnings if -Wimplicit-fallthrough added to CFLAGS
#if __has_c_attribute(fallthrough)
#define HL_FALLTHROUGH [[fallthrough]];
#else
/* Fall back to nothing */
#define HL_FALLTHROUGH
#endif

// Macro to mark function or variable as deprecated/obsolete
#if __has_c_attribute(deprecated)
#define HL_DEPRECATED [[deprecated]]
#else
// Make it vanish
#define HL_DEPRECATED
#endif

// Macro to mark function or variable as private to HAMLIB
//   and unsafe for application use
#if __has_c_attribute(deprecated) && !defined(IN_HAMLIB)
#define HL_PRIVATE [[deprecated("HAMLIB private data")]]
#else
#define HL_PRIVATE
#endif

/**
 * \addtogroup rig
 * @{
 */

/*! \file rig.h
 *  \brief Hamlib rig data structures.
 *
 *  This file contains the data structures and definitions for the Hamlib rig API.
 *  see the rig.c file for more details on the rig API.
 */


/* __BEGIN_DECLS should be used at the beginning of your declarations,
 * so that C++ compilers don't mangle their names.  Use __END_DECLS at
 * the end of C declarations. */
//! @cond Doxygen_Suppress
#undef __BEGIN_DECLS
#undef __END_DECLS
#ifdef __cplusplus
#  define __BEGIN_DECLS extern "C" {
#  define __END_DECLS }
#else
#  define __BEGIN_DECLS      /* empty */
#  define __END_DECLS        /* empty */
#endif
//! @endcond

//! @cond Doxygen_Suppress
// Relics from the days of char * as generic pointer
#define rig_ptr_t     void *
#define amp_ptr_t     void *
//! @endcond

#include <hamlib/rig_dll.h>

#ifndef SWIGLUA
//! @cond Doxygen_Suppress
#define CONSTANT_64BIT_FLAG(BIT) (1ull << (BIT))
//! @endcond
#else
/* SWIG's older Lua generator doesn't grok ull due to Lua using a
   double-precision floating point type internally for number
   representations (max 53 bits of precision) so makes a string
   constant from a constant number literal using ull */
// #define CONSTANT_64BIT_FLAG(BIT) (1 << (BIT))
// #define SWIGLUAHIDE
/* But this appears to have been fixed so we'll use the correct one now
   If you have the older version of SWIG comment out this line and use
   the two above */
// This 1ul definition works on swig 4.0.1 and lua 5.3.5
#define CONSTANT_64BIT_FLAG(BIT) (1ul << (BIT))
#endif

__BEGIN_DECLS

/**
 * \brief size of cookie request buffer
 * Minimum size of cookie buffer to pass to rig_cookie
 */
// cookie is 26-char time code plus 10-char (2^31-1) random number
#define HAMLIB_COOKIE_SIZE 37
extern int cookie_use;  // this is global as once one client requests it everybody needs to honor it
extern int skip_init;  // allow rigctl to skip any radio commands at startup

//! @cond Doxygen_Suppress
extern HAMLIB_EXPORT_VAR(const char) hamlib_version[];
extern HAMLIB_EXPORT_VAR(const char) hamlib_copyright[];
extern HAMLIB_EXPORT_VAR(const char *) hamlib_version2;
extern HAMLIB_EXPORT_VAR(const char *) hamlib_copyright2;
//! @endcond

/**
 * \brief Hamlib error codes
 *
 * Error code definition that can be returned by the Hamlib functions.
 * Unless stated otherwise, in case of error Hamlib functions return the
 * negative value of `rig_errcode_e` definitions, or `RIG_OK` when
 * successful.
 */
enum rig_errcode_e {
    RIG_OK = 0,     /*!< \c 0 No error, operation completed successfully */
    RIG_EINVAL,     /*!< \c 1 Invalid parameter */
    RIG_ECONF,      /*!< \c 2 Invalid configuration (serial,..) */
    RIG_ENOMEM,     /*!< \c 3 Memory shortage */
    RIG_ENIMPL,     /*!< \c 4 Function not implemented, but will be */
    RIG_ETIMEOUT,   /*!< \c 5 Communication timed out */
    RIG_EIO,        /*!< \c 6 IO error, including open failed */
    RIG_EINTERNAL,  /*!< \c 7 Internal Hamlib error, huh! */
    RIG_EPROTO,     /*!< \c 8 Protocol error */
    RIG_ERJCTED,    /*!< \c 9 Command rejected by the rig */
    RIG_ETRUNC,     /*!< \c 10 Command performed, but arg truncated */
    RIG_ENAVAIL,    /*!< \c 11 Function not available */
    RIG_ENTARGET,   /*!< \c 12 VFO not targetable */
    RIG_BUSERROR,   /*!< \c 13 Error talking on the bus */
    RIG_BUSBUSY,    /*!< \c 14 Collision on the bus */
    RIG_EARG,       /*!< \c 15 NULL RIG handle or any invalid pointer parameter in get arg */
    RIG_EVFO,       /*!< \c 16 Invalid VFO */
    RIG_EDOM,       /*!< \c 17 Argument out of domain of func */
    RIG_EDEPRECATED,/*!< \c 18 Function deprecated */
    RIG_ESECURITY,  /*!< \c 19 Security error */
    RIG_EPOWER,     /*!< \c 20 Rig not powered on */
    RIG_ELIMIT,     /*!< \c 21 Limit exceeded */
    RIG_EACCESS,    /*!< \c 22 Access denied -- e.g. port already in use */
    RIG_EEND        // MUST BE LAST ITEM IN LAST
};

/**
 * \brief Determines if the given error code indicates a "soft" error
 * Soft errors are caused by invalid parameters and software/hardware features
 * and cannot be fixed by retries or by re-initializing hardware.
 */
#define RIG_IS_SOFT_ERRCODE(errcode) (errcode == -RIG_EINVAL || errcode == -RIG_ENIMPL || errcode == -RIG_ERJCTED \
    || errcode == -RIG_ETRUNC || errcode == -RIG_ENAVAIL || errcode == -RIG_ENTARGET \
    || errcode == -RIG_EVFO || errcode == -RIG_EDOM || errcode == -RIG_EDEPRECATED \
    || errcode == -RIG_ESECURITY || errcode == -RIG_EPOWER)

/**
 * \brief Token in the netrigctl protocol for returning error code
 */
#define NETRIGCTL_RET "RPRT "


/**
 *\brief Hamlib debug levels
 *
 * NOTE: Numeric order matters for debug level
 *
 * \sa rig_set_debug()
 */
enum rig_debug_level_e {
    RIG_DEBUG_NONE = 0, /*!< no bug reporting */
    RIG_DEBUG_BUG,      /*!< serious bug */
    RIG_DEBUG_ERR,      /*!< error case (e.g. protocol, memory allocation) */
    RIG_DEBUG_WARN,     /*!< warning */
    RIG_DEBUG_VERBOSE,  /*!< verbose */
    RIG_DEBUG_TRACE,    /*!< tracing */
    RIG_DEBUG_CACHE     /*!< caching */
};


/* --------------- Rig capabilities -----------------*/

/* Forward struct references
 *  may also include structures defined elsewhere,
 *  but pointed to by rig
 */

struct rig;
struct rig_state;
struct rig_cache;
struct rig_private;
struct hamlib_port;
typedef struct hamlib_port hamlib_port_t;

/**
 * \brief Rig structure definition (see rig for details).
 */
typedef struct s_rig RIG;

//! @cond Doxygen_Suppress
#define HAMLIB_RIGNAMSIZ 30
#define HAMLIB_RIGVERSIZ 8
#define HAMLIB_FILPATHLEN 512
#define HAMLIB_FRQRANGESIZ 30
#define HAMLIB_MAXCHANDESC 30      /* describe channel eg: "WWV 5 MHz" */
#define HAMLIB_TSLSTSIZ 20         /* max tuning step list size, zero ended */
#define HAMLIB_FLTLSTSIZ 60        /* max mode/filter list size, zero ended */
#define HAMLIB_MAXDBLSTSIZ 8       /* max preamp/att levels supported, zero ended */
#define HAMLIB_CHANLSTSIZ 16       /* max mem_list size, zero ended */
#define HAMLIB_MAX_AGC_LEVELS 8       /* max AGC levels supported */
#define HAMLIB_MAX_SPECTRUM_SCOPES 4 /* max number of spectrum scopes supported */
#define HAMLIB_MAX_SPECTRUM_MODES 5 /* max number of spectrum modes supported */
#define HAMLIB_MAX_SPECTRUM_AVG_MODES 12 /* max number of spectrum averaging modes supported */
#define HAMLIB_MAX_SPECTRUM_SPANS 20 /* max number of spectrum modes supported */
#define HAMLIB_MAX_SPECTRUM_DATA 2048 /* max number of data bytes in a single spectrum line */
#define HAMLIB_MAX_CAL_LENGTH 32   /* max calibration plots in cal_table_t */
#define HAMLIB_MAX_MODES 63
#define HAMLIB_MAX_VFOS 31
#define HAMLIB_MAX_ROTORS 31
#define HAMLIB_MAX_VFO_OPS 31
#define HAMLIB_MAX_AMP_OPS 31
#define HAMLIB_MAX_AMP_STATUS 31
#define HAMLIB_MAX_RSCANS 31
#define HAMLIB_MAX_SNAPSHOT_PACKET_SIZE 16384 /* maximum number of bytes in a UDP snapshot packet */
//! @endcond


/**
 * \brief CTCSS and DCS type definition.
 *
 * Continuous Tone Controlled Squelch System (CTCSS)
 * sub-audible tone frequency are expressed in \em tenth of Hz.
 * For example, the subaudible tone of 88.5 Hz is represented within
 * Hamlib by 885.
 *
 * Digitally-Coded Squelch codes are simple direct integers.
 */
typedef unsigned int tone_t;
#define CTCSS_LIST_SIZE 60
#define DCS_LIST_SIZE 128


/**
 * \brief Port type
 * 
 * Note: All rigs may use a network:port address ( e.g. tcp/serial adapter)
 */
typedef enum rig_port_e {
    RIG_PORT_NONE = 0,      /*!< No port */
    RIG_PORT_SERIAL,        /*!< Serial */
    RIG_PORT_NETWORK,       /*!< Network socket type */
    RIG_PORT_DEVICE,        /*!< Device driver, like the WiNRADiO */
    RIG_PORT_PACKET,        /*!< AX.25 network type, e.g. SV8CS protocol */
    RIG_PORT_DTMF,          /*!< DTMF protocol bridge via another rig, eg. Kenwood Sky Cmd System */
    RIG_PORT_ULTRA,         /*!< IrDA Ultra protocol! */
    RIG_PORT_RPC,           /*!< RPC wrapper */
    RIG_PORT_PARALLEL,      /*!< Parallel port */
    RIG_PORT_USB,           /*!< USB port */
    RIG_PORT_UDP_NETWORK,   /*!< UDP Network socket type */
    RIG_PORT_CM108,         /*!< CM108 GPIO */
    RIG_PORT_GPIO,          /*!< GPIO */
    RIG_PORT_GPION,         /*!< GPIO inverted */
    RIG_PORT_CUSTOM,        /*!< Backend-managed transport that needs more than a single
                                 TCP/UDP socket (e.g. the Icom network protocol's
                                 multi-socket session); the frontend opens no port. */
} rig_port_t;


/**
 * \brief Serial parity
 */
enum serial_parity_e {
    RIG_PARITY_NONE = 0,    /*!< No parity */
    RIG_PARITY_ODD,         /*!< Odd */
    RIG_PARITY_EVEN,        /*!< Even */
    RIG_PARITY_MARK,        /*!< Mark */
    RIG_PARITY_SPACE        /*!< Space */
};


/**
 * \brief Serial handshake
 */
enum serial_handshake_e {
    RIG_HANDSHAKE_NONE = 0, /*!< No handshake */
    RIG_HANDSHAKE_XONXOFF,  /*!< Software XON/XOFF */
    RIG_HANDSHAKE_HARDWARE  /*!< Hardware CTS/RTS */
};


/**
 * \brief Serial control state
 */
enum serial_control_state_e {
    RIG_SIGNAL_UNSET = 0,   /*!< Unset or tri-state */
    RIG_SIGNAL_ON,          /*!< ON */
    RIG_SIGNAL_OFF          /*!< OFF */
};


/**
 * \brief Rig type flags
 */
typedef enum {
    RIG_FLAG_RECEIVER = (1 << 1),       /*!< Receiver 2 */
    RIG_FLAG_TRANSMITTER = (1 << 2),    /*!< Transmitter 4 */
    RIG_FLAG_SCANNER = (1 << 3),        /*!< Scanner 8 */
    RIG_FLAG_MOBILE = (1 << 4),         /*!< mobile sized 16 */
    RIG_FLAG_HANDHELD = (1 << 5),       /*!< handheld sized 32 */
    RIG_FLAG_COMPUTER = (1 << 6),       /*!< "Computer" rig 64 */
    RIG_FLAG_TRUNKING = (1 << 7),       /*!< has trunking 128 */
    RIG_FLAG_APRS = (1 << 8),           /*!< has APRS 256 */
    RIG_FLAG_TNC = (1 << 9),            /*!< has TNC 512 */
    RIG_FLAG_DXCLUSTER = (1 << 10),     /*!< has DXCluster 1024 */
    RIG_FLAG_TUNER = (1 << 11)          /*!< dumb tuner 2048 */
} rig_type_t;

/**
 * \brief AGC delay settings
 */
/* TODO: kill me, and replace by real AGC delay */
enum agc_level_e {
    RIG_AGC_OFF = 0,
    RIG_AGC_SUPERFAST,
    RIG_AGC_FAST,
    RIG_AGC_SLOW,
    RIG_AGC_USER,           /*!< user selectable -- RIG_LEVEL_AGC to set USER level  */
    RIG_AGC_MEDIUM,
    RIG_AGC_AUTO,
    RIG_AGC_LONG,
    RIG_AGC_ON,             /*!< Turns AGC ON -- Kenwood -- restores last level set */
    RIG_AGC_NONE            /*!< Rig does not have CAT AGC control */
};

/* AGC level name strings — used in string tables and gran enum values */
#define RIG_AGC_STRING_OFF       "OFF"
#define RIG_AGC_STRING_SUPERFAST "SUPERFAST"
#define RIG_AGC_STRING_FAST      "FAST"
#define RIG_AGC_STRING_SLOW      "SLOW"
#define RIG_AGC_STRING_USER      "USER"
#define RIG_AGC_STRING_MEDIUM    "MEDIUM"
#define RIG_AGC_STRING_AUTO      "AUTO"
#define RIG_AGC_STRING_LONG      "LONG"

/* AGC enum pairs for gran_t.step.s (number=name format) */
#define RIG_AGC_ENUM_OFF       "0=" RIG_AGC_STRING_OFF
#define RIG_AGC_ENUM_SUPERFAST "1=" RIG_AGC_STRING_SUPERFAST
#define RIG_AGC_ENUM_FAST      "2=" RIG_AGC_STRING_FAST
#define RIG_AGC_ENUM_SLOW      "3=" RIG_AGC_STRING_SLOW
#define RIG_AGC_ENUM_USER      "4=" RIG_AGC_STRING_USER
#define RIG_AGC_ENUM_MEDIUM    "5=" RIG_AGC_STRING_MEDIUM
#define RIG_AGC_ENUM_AUTO      "6=" RIG_AGC_STRING_AUTO
#define RIG_AGC_ENUM_LONG      "7=" RIG_AGC_STRING_LONG


//! @cond Doxygen_Suppress
#define RIG_FLAG_TRANSCEIVER (RIG_FLAG_RECEIVER|RIG_FLAG_TRANSMITTER)
#define RIG_TYPE_MASK (RIG_FLAG_TRANSCEIVER|RIG_FLAG_SCANNER|RIG_FLAG_MOBILE|RIG_FLAG_HANDHELD|RIG_FLAG_COMPUTER|RIG_FLAG_TRUNKING|RIG_FLAG_TUNER)

#define RIG_TYPE_OTHER      0
#define RIG_TYPE_TRANSCEIVER    RIG_FLAG_TRANSCEIVER
#define RIG_TYPE_HANDHELD       (RIG_FLAG_TRANSCEIVER|RIG_FLAG_HANDHELD)
#define RIG_TYPE_MOBILE         (RIG_FLAG_TRANSCEIVER|RIG_FLAG_MOBILE)
#define RIG_TYPE_RECEIVER       RIG_FLAG_RECEIVER
#define RIG_TYPE_PCRECEIVER     (RIG_FLAG_COMPUTER|RIG_FLAG_RECEIVER)
#define RIG_TYPE_SCANNER        (RIG_FLAG_SCANNER|RIG_FLAG_RECEIVER)
#define RIG_TYPE_TRUNKSCANNER   (RIG_TYPE_SCANNER|RIG_FLAG_TRUNKING)
#define RIG_TYPE_COMPUTER       (RIG_FLAG_TRANSCEIVER|RIG_FLAG_COMPUTER)
#define RIG_TYPE_TUNER          RIG_FLAG_TUNER
//! @endcond


/**
 * \brief Development status of the backend
 */
enum rig_status_e {
    RIG_STATUS_ALPHA = 0,   /*!< Alpha quality, i.e. development */
    RIG_STATUS_UNTESTED,    /*!< Written from available specs, rig unavailable for test, feedback wanted! */
    RIG_STATUS_BETA,        /*!< Beta quality */
    RIG_STATUS_STABLE,      /*!< Stable */
    RIG_STATUS_BUGGY        /*!< Was stable, but something broke it! */
    /* RIG_STATUS_NEW  *     *!< Initial release of code
     * !! Use of RIG_STATUS_NEW is deprecated. Do not use it anymore */
};

/**
 * \brief Map all deprecated RIG_STATUS_NEW references to
 *        RIG_STATUS_UNTESTED for backward compatibility
 */
#define RIG_STATUS_NEW  RIG_STATUS_UNTESTED


/**
 * \brief Repeater shift type
 */
typedef enum {
    RIG_RPT_SHIFT_NONE = 0, /*!< No repeater shift */
    RIG_RPT_SHIFT_MINUS,    /*!< "-" shift */
    RIG_RPT_SHIFT_PLUS      /*!< "+" shift */
} rptr_shift_t;


/**
 * \brief Split mode
 */
typedef enum {
    RIG_SPLIT_OFF = 0,        /*!< Split mode disabled */
    RIG_SPLIT_ON,             /*!< Split mode enabled */
} split_t;


/**
 * \brief Frequency type
 *
 * Frequency type unit in Hz, able to hold SHF frequencies.
 */
typedef double freq_t;

/**
 * \brief printf(3) format to be used for freq_t type
 */
#define PRIfreq ".0f"

/**
 * \brief scanf(3) format to be used for freq_t type
 */
#define SCNfreq "lf"
/**
 * \brief printf(3) format to be used for freq_t type
 */
#define FREQFMT SCNfreq


/**
 * \brief Short frequency type
 *
 * Frequency in Hz restricted to 31bits, suitable for offsets, shifts, etc..
 */
typedef signed long shortfreq_t;

/** \brief \c Macro to return Hz when f=Hz  */
#define Hz(f)   ((freq_t)(f))
/** \brief \c Macro to return Hz when f=kHz  */
#define kHz(f)  ((freq_t)((f)*(freq_t)1000))
/** \brief \c Macro to return Hz when f=MHz  */
#define MHz(f)  ((freq_t)((f)*(freq_t)1000000))
/** \brief \c Macro to return Hz when f=GHz  */
#define GHz(f)  ((freq_t)((f)*(freq_t)1000000000))

/** \brief \c Macro to return short Hz when f=Hz  */
#define s_Hz(f)     ((shortfreq_t)(f))
/** \brief \c Macro to return short Hz when f=kHz  */
#define s_kHz(f)    ((shortfreq_t)((f)*(shortfreq_t)1000))
/** \brief \c Macro to return short Hz when f=MHz  */
#define s_MHz(f)    ((shortfreq_t)((f)*(shortfreq_t)1000000))
/** \brief \c Macro to return short Hz when f=GHz  */
#define s_GHz(f)    ((shortfreq_t)((f)*(shortfreq_t)1000000000))

/** \brief \c Frequency none -- used as default value for checking  */
#define RIG_FREQ_NONE Hz(0)


/**
 * \brief VFO definition
 *
 * There are several ways of using a vfo_t. For most cases, using RIG_VFO_A,
 * RIG_VFO_B, RIG_VFO_CURR, etc., as opaque macros should suffice.
 *
 * Strictly speaking a VFO is Variable Frequency Oscillator.
 * Here, it is referred as a tunable channel, from the radio operator's
 * point of view. The channel can be designated individually by its real
 * number, or by using an alias.
 *
 * Aliases may or may not be honored by a backend and are defined using
 * high significant bits, i.e. RIG_VFO_MEM, RIG_VFO_MAIN, etc.
 */
typedef unsigned int vfo_t;

/** \brief '' -- used in caps */

#define RIG_VFO_N(n)        (1u<<(n))

/** \brief \c VFONone -- vfo unknown */
#define RIG_VFO_NONE        0

/** \brief \c VFOA -- VFO A */
#define RIG_VFO_A           RIG_VFO_N(0)

/** \brief \c VFOB -- VFO B */
#define RIG_VFO_B           RIG_VFO_N(1)

/** \brief \c VFOC -- VFO C */
#define RIG_VFO_C           RIG_VFO_N(2)

// Any addition VFOS need to go from 3-20
// To maintain backward compatibility these values cannot change

/** \brief \c SubA -- alias for SUB_A */
#define RIG_VFO_SUB_A       RIG_VFO_N(21)

/** \brief \c SubB -- alias for SUB_B */
#define RIG_VFO_SUB_B       RIG_VFO_N(22)

/** \brief \c SubC -- alias for SUB_B */
#define RIG_VFO_SUB_C       RIG_VFO_N(3)

/** \brief \c MainA -- alias for MAIN_A */
#define RIG_VFO_MAIN_A      RIG_VFO_N(23)

/** \brief \c MainB -- alias for MAIN_B */
#define RIG_VFO_MAIN_B      RIG_VFO_N(24)

/** \brief \c MainC -- alias for MAIN_C */
#define RIG_VFO_MAIN_C      RIG_VFO_N(4)

/** \brief \c Other -- alias for OTHER -- e.g. Icom rigs without get_vfo capability */
#define RIG_VFO_OTHER       RIG_VFO_N(5)

/** \brief \c Sub -- alias for SUB */
#define RIG_VFO_SUB         RIG_VFO_N(25)

/** \brief \c Main -- alias for MAIN */
#define RIG_VFO_MAIN        RIG_VFO_N(26)

/** \brief \c VFO -- means (last or any)VFO mode, with set_vfo */
#define RIG_VFO_VFO         RIG_VFO_N(27)

/** \brief \c MEM -- means Memory mode, to be used with set_vfo */
#define RIG_VFO_MEM         RIG_VFO_N(28)

/** \brief \c currVFO -- current "tunable channel"/VFO */
#define RIG_VFO_CURR        RIG_VFO_N(29)

/** \brief \c Flag to set if VFO can transmit */
#define RIG_VFO_TX_FLAG     RIG_VFO_N(30)

/** \brief \c Flag to set all VFOS */
#define RIG_VFO_ALL     RIG_VFO_N(31)

// we can also use RIG_VFO_N(31) if needed

// Misc VFO Macros

/** \brief \c Macro to tell you if VFO can transmit */
#define RIG_VFO_TX_VFO(v)   ((v)|RIG_VFO_TX_FLAG)

/** \brief \c TX -- alias for split tx or uplink, of VFO_CURR */
#define RIG_VFO_TX          RIG_VFO_TX_VFO(RIG_VFO_CURR)

/** \brief \c RX -- alias for split rx or downlink */
#define RIG_VFO_RX          RIG_VFO_CURR


/*
 * targetable bitfields, for internal use.
 * In rig.c lack of a flag will cause a VFO change if needed
 * So setting this flag will mean the backend handles any VFO needs
 * For many rigs RITXIT, PTT, MEM, and BANK are non-VFO commands so need these flags to avoid unnecessary VFO swapping
 */
//! @cond Doxygen_Suppress
#define RIG_TARGETABLE_NONE 0
#define RIG_TARGETABLE_FREQ (1<<0)
#define RIG_TARGETABLE_MODE (1<<1) // mode by vfo or same mode on both vfos
#define RIG_TARGETABLE_PURE (1<<2) // deprecated -- not used -- reuse it
#define RIG_TARGETABLE_TONE (1<<3)
#define RIG_TARGETABLE_FUNC (1<<4)
#define RIG_TARGETABLE_LEVEL (1<<5)
#define RIG_TARGETABLE_RITXIT (1<<6)
#define RIG_TARGETABLE_PTT (1<<7)
#define RIG_TARGETABLE_MEM (1<<8)
#define RIG_TARGETABLE_BANK (1<<9)
#define RIG_TARGETABLE_ANT (1<<10)
#define RIG_TARGETABLE_ROOFING (1<<11) // roofing filter targetable by VFO
#define RIG_TARGETABLE_SPECTRUM (1<<12) // spectrum scope targetable by VFO
#define RIG_TARGETABLE_BAND (1<<13) // Band select -- e.g. Yaesu BS command
#define RIG_TARGETABLE_COMMON (RIG_TARGETABLE_RITXIT | RIG_TARGETABLE_PTT | RIG_TARGETABLE_MEM | RIG_TARGETABLE_BANK)
#define RIG_TARGETABLE_ALL  0x7fffffff
//! @endcond
//
//
// Newer Icoms like the 9700 and 910 have VFOA/B on both Main & Sub
// Compared to older rigs which have one or the other
// So we need to distinguish between them
//! @cond Doxygen_Suppress
#define VFO_HAS_A_B ((STATE(rig)->vfo_list & (RIG_VFO_A|RIG_VFO_B)) == (RIG_VFO_A|RIG_VFO_B))
#define VFO_HAS_MAIN_SUB ((STATE(rig)->vfo_list & (RIG_VFO_MAIN|RIG_VFO_SUB)) == (RIG_VFO_MAIN|RIG_VFO_SUB))
#define VFO_HAS_MAIN_SUB_ONLY ((!VFO_HAS_A_B) & VFO_HAS_MAIN_SUB)
#define VFO_HAS_MAIN_SUB_A_B_ONLY (VFO_HAS_A_B & VFO_HAS_MAIN_SUB)
#define VFO_HAS_A_B_ONLY (VFO_HAS_A_B & (!VFO_HAS_MAIN_SUB))
#define VFO_DUAL (RIG_VFO_MAIN_A|RIG_VFO_MAIN_B|RIG_VFO_SUB_A|RIG_VFO_SUB_B)
#define VFO_HAS_DUAL ((STATE(rig)->vfo_list & VFO_DUAL) == VFO_DUAL)
//! @endcond

/**
 * \brief Macro for bandpass to be set to normal
 * \def RIG_PASSBAND_NORMAL
 */
#define RIG_PASSBAND_NORMAL     s_Hz(0)

/**
 * \brief Macro for bandpass to be left alone
 */
#define RIG_PASSBAND_NOCHANGE   s_Hz(-1)

/**
 *
 * \sa rig_passband_normal(), rig_passband_narrow(), rig_passband_wide()
 */
typedef shortfreq_t pbwidth_t;

typedef float agc_time_t;

typedef enum dcd_e {
    RIG_DCD_OFF = 0,    /*!< Squelch closed */
    RIG_DCD_ON          /*!< Squelch open */
} dcd_t;


/**
 * \brief DCD (Data Carrier Detect) type
 *
 * \sa rig_get_dcd()
 */
typedef enum dcd_type_e {
    RIG_DCD_NONE = 0,   /*!< No DCD available */
    RIG_DCD_RIG,        /*!< Rig has DCD status support, i.e. rig has get_dcd cap */
    RIG_DCD_SERIAL_DSR, /*!< DCD status from serial DSR signal */
    RIG_DCD_SERIAL_CTS, /*!< DCD status from serial CTS signal */
    RIG_DCD_SERIAL_CAR, /*!< DCD status from serial CD signal */
    RIG_DCD_PARALLEL,   /*!< DCD status from parallel port pin */
    RIG_DCD_CM108,      /*!< DCD status from CM108 vol dn pin */
    RIG_DCD_GPIO,       /*!< DCD status from GPIO pin */
    RIG_DCD_GPION,      /*!< DCD status from inverted GPIO pin */
} dcd_type_t;


/**
 * \brief PTT status
 */
typedef enum {
    RIG_PTT_OFF = 0,    /*!< PTT deactivated */
    RIG_PTT_ON,         /*!< PTT activated */
    RIG_PTT_ON_MIC,     /*!< PTT Mic only, fallbacks on RIG_PTT_ON if unavailable */
    RIG_PTT_ON_DATA     /*!< PTT Data (Mic-muted), fallbacks on RIG_PTT_ON if unavailable */
} ptt_t;


/**
 * \brief PTT (Push To Talk) type
 *
 * The method used to activate the transmitter of a radio.
 *
 * \sa rig_get_ptt()
 */
typedef enum ptt_type_e {
    RIG_PTT_NONE = 0,       /*!< No PTT available */
    RIG_PTT_RIG,            /*!< Legacy PTT (CAT PTT) */
    RIG_PTT_SERIAL_DTR,     /*!< PTT control through serial DTR signal */
    RIG_PTT_SERIAL_RTS,     /*!< PTT control through serial RTS signal */
    RIG_PTT_PARALLEL,       /*!< PTT control through parallel port */
    RIG_PTT_RIG_MICDATA,    /*!< Legacy PTT (CAT PTT), supports RIG_PTT_ON_MIC/RIG_PTT_ON_DATA */
    RIG_PTT_CM108,          /*!< PTT control through CM108 GPIO pin */
    RIG_PTT_GPIO,           /*!< PTT control through GPIO pin */
    RIG_PTT_GPION,          /*!< PTT control through inverted GPIO pin */
} ptt_type_t;


/**
 * \brief Radio power state
 */
typedef enum {
    RIG_POWER_OFF =     0,          /*!< Power off */
    RIG_POWER_ON =      (1 << 0),   /*!< Power on */
    RIG_POWER_STANDBY = (1 << 1),   /*!< Standby */
    RIG_POWER_OPERATE = (1 << 2),   /*!< Operate (from Standby) */
    RIG_POWER_UNKNOWN = (1 << 3)    /*!< Unknown power status */
} powerstat_t;


/**
 * \brief Reset operation
 */
typedef enum {
    RIG_RESET_NONE =    0,          /*!< No reset */
    RIG_RESET_SOFT =    (1 << 0),   /*!< Software reset */
    RIG_RESET_VFO =     (1 << 1),   /*!< VFO reset */
    RIG_RESET_MCALL =   (1 << 2),   /*!< Memory clear */
    RIG_RESET_MASTER =  (1 << 3)    /*!< Master reset */
} reset_t;


/**
 * The client application using Hamlib.
 */
typedef enum client_e {
    RIG_CLIENT_UNKNOWN,     /*!< Not known, could be any application. */
    RIG_CLIENT_WSJTX,       /*!< Well known digital application that includes FT8 and FT4. */
    RIG_CLIENT_GPREDICT     /*!< Satellite prediction and tracking application. */
} client_t;


/**
 * \brief VFO operation
 *
 * A VFO operation is an action on a VFO (or tunable memory).
 * The difference with a function is that an action has no on/off
 * status, it is performed at once.
 *
 * NOTE: the vfo argument for some vfo operation may be irrelevant,
 * and thus will be ignored.
 *
 * The VFO/MEM "mode" is set by #rig_set_vfo.\n
 * \c STRING used in rigctl
 *
 * \sa rig_parse_vfo_op(), rig_strvfop()
 */
typedef enum {
    RIG_OP_NONE =       0,          /*!< '' No VFO_OP */
    RIG_OP_CPY =        (1 << 0),   /*!< \c CPY -- VFO A = VFO B */
    RIG_OP_XCHG =       (1 << 1),   /*!< \c XCHG -- Exchange VFO A/B */
    RIG_OP_FROM_VFO =   (1 << 2),   /*!< \c FROM_VFO -- VFO->MEM */
    RIG_OP_TO_VFO =     (1 << 3),   /*!< \c TO_VFO -- MEM->VFO */
    RIG_OP_MCL =        (1 << 4),   /*!< \c MCL -- Memory clear */
    RIG_OP_UP =         (1 << 5),   /*!< \c UP -- UP increment VFO freq by tuning step*/
    RIG_OP_DOWN =       (1 << 6),   /*!< \c DOWN -- DOWN decrement VFO freq by tuning step*/
    RIG_OP_BAND_UP =    (1 << 7),   /*!< \c BAND_UP -- Band UP */
    RIG_OP_BAND_DOWN =  (1 << 8),   /*!< \c BAND_DOWN -- Band DOWN */
    RIG_OP_LEFT =       (1 << 9),   /*!< \c LEFT -- LEFT */
    RIG_OP_RIGHT =      (1 << 10),  /*!< \c RIGHT -- RIGHT */
    RIG_OP_TUNE =       (1 << 11),  /*!< \c TUNE -- Start tune */
    RIG_OP_TOGGLE =     (1 << 12)   /*!< \c TOGGLE -- Toggle VFOA and VFOB */
} vfo_op_t;

/**
 * \brief Band enumeration
 *
 * Some rig commands like Yaesu band select know about bands
 *
 * \sa rig_set_level()
 */
typedef enum { // numbers here reflect the Yaesu values
    RIG_BAND_160M = 0,      /*!< \c 160M */
    RIG_BAND_80M  = 1,      /*!< \c 80M */
    RIG_BAND_60M  = 2,      /*!< \c 60M */
    RIG_BAND_40M  = 3,      /*!< \c 40M */
    RIG_BAND_30M  = 4,      /*!< \c 30M */
    RIG_BAND_20M  = 5,      /*!< \c 20M */
    RIG_BAND_17M  = 6,      /*!< \c 17M */
    RIG_BAND_15M  = 7,      /*!< \c 15M */
    RIG_BAND_12M  = 8,      /*!< \c 12M */
    RIG_BAND_10M  = 9,      /*!< \c 10M */
    RIG_BAND_6M   = 10,     /*!< \c 6M */
    RIG_BAND_GEN = 11,      /*!< \c 60M */
    RIG_BAND_MW  = 12,      /*!< \c Medium Wave */
    RIG_BAND_UNUSED  = 13,  /*!< \c Medium Wave */
    RIG_BAND_AIR = 14,      /*!< \c Air band */
    RIG_BAND_144MHZ = 15,   /*!< \c 144MHz */
    RIG_BAND_430MHZ = 16,   /*!< \c 430MHz */
} hamlib_band_t;

typedef enum { // numbers here reflect generic values -- need to map to rig values
    RIG_BANDSELECT_UNUSED = CONSTANT_64BIT_FLAG(0),      /*!< \c Unused */
    RIG_BANDSELECT_2200M  = CONSTANT_64BIT_FLAG(1),      /*!< \c 160M */
    RIG_BANDSELECT_600M   = CONSTANT_64BIT_FLAG(2),      /*!< \c 160M */
    RIG_BANDSELECT_160M   = CONSTANT_64BIT_FLAG(3),      /*!< \c 160M */
    RIG_BANDSELECT_80M    = CONSTANT_64BIT_FLAG(4),      /*!< \c 80M */
    RIG_BANDSELECT_60M    = CONSTANT_64BIT_FLAG(5),      /*!< \c 60M */
    RIG_BANDSELECT_40M    = CONSTANT_64BIT_FLAG(6),      /*!< \c 40M */
    RIG_BANDSELECT_30M    = CONSTANT_64BIT_FLAG(7),      /*!< \c 30M */
    RIG_BANDSELECT_20M    = CONSTANT_64BIT_FLAG(8),      /*!< \c 20M */
    RIG_BANDSELECT_17M    = CONSTANT_64BIT_FLAG(9),      /*!< \c 17M */
    RIG_BANDSELECT_15M    = CONSTANT_64BIT_FLAG(10),      /*!< \c 15M */
    RIG_BANDSELECT_12M    = CONSTANT_64BIT_FLAG(11),     /*!< \c 12M */
    RIG_BANDSELECT_10M    = CONSTANT_64BIT_FLAG(12),     /*!< \c 10M */
    RIG_BANDSELECT_6M     = CONSTANT_64BIT_FLAG(13),     /*!< \c 6M */
    RIG_BANDSELECT_WFM    = CONSTANT_64BIT_FLAG(14),     /*!< \c IC705 74.8-108 */
    RIG_BANDSELECT_GEN    = CONSTANT_64BIT_FLAG(15),     /*!< \c 60M */
    RIG_BANDSELECT_MW     = CONSTANT_64BIT_FLAG(16),     /*!< \c Medium Wave */
    RIG_BANDSELECT_AIR    = CONSTANT_64BIT_FLAG(17),     /*!< \c Air band */
    RIG_BANDSELECT_4M     = CONSTANT_64BIT_FLAG(18),     /*!< \c 70MHz */
    RIG_BANDSELECT_2M     = CONSTANT_64BIT_FLAG(19),     /*!< \c 144MHz */
    RIG_BANDSELECT_1_25M  = CONSTANT_64BIT_FLAG(20),     /*!< \c 222MHz */
    RIG_BANDSELECT_70CM   = CONSTANT_64BIT_FLAG(21),     /*!< \c 420MHz */
    RIG_BANDSELECT_33CM   = CONSTANT_64BIT_FLAG(22),     /*!< \c 902MHz */
    RIG_BANDSELECT_23CM   = CONSTANT_64BIT_FLAG(23),     /*!< \c 1240MHz */
    RIG_BANDSELECT_13CM   = CONSTANT_64BIT_FLAG(24),     /*!< \c 2300MHz */
    RIG_BANDSELECT_9CM    = CONSTANT_64BIT_FLAG(25),     /*!< \c 3300MHz */
    RIG_BANDSELECT_5CM    = CONSTANT_64BIT_FLAG(26),     /*!< \c 5650MHz */
    RIG_BANDSELECT_3CM    = CONSTANT_64BIT_FLAG(27),     /*!< \c 10000MHz */
} hamlib_bandselect_t;


#define RIG_BANDSELECT_LF (RIG_BANDSELECT_2200M | RIG_BANDSELECT_600M)
#define RIG_BANDSELECT_HF (RIG_BANDSELECT_160M | RIG_BANDSELECT_80M | RIG_BANDSELECT_60M | RIG_BANDSELECT_40M\
| RIG_BANDSELECT_30M | RIG_BANDSELECT_20M | RIG_BANDSELECT_17M | RIG_BANDSELECT_15M | RIG_BANDSELECT_12M\
| RIG_BANDSELECT_10M | RIG_BANDSELECT_6M)
#define RIG_BANDSELECT_VHF (RIG_BANDSELECT_AIR | RIG_BANDSELECT_2M \
                            | RIG_BANDSELECT_1_25M)
#define RIG_BANDSELECT_UHF (RIG_BANDSELECT_70CM)
#define RIG_BANDSELECT_ALL (RIG_BANDSELECT_LF | RIG_BANDSELECT_HF \
                            | RIG_BANDSELECT_VHF | RIG_BANDSELECT_UHF \
                            | RIG_BANDSELECT_WFM | RIG_BANDSELECT_GEN \
                            | RIG_BANDSELECT_MW | RIG_BANDSELECT_4M \
                            | RIG_BANDSELECT_33CM | RIG_BANDSELECT_23CM \
                            | RIG_BANDSELECT_13CM | RIG_BANDSELECT_9CM \
                            | RIG_BANDSELECT_5CM | RIG_BANDSELECT_3CM)


/**
 * \brief Rig Scan operation
 *
 * Various scan operations supported by a rig.\n
 * \c STRING used in rigctl
 *
 * \sa rig_parse_scan(), rig_strscan()
 */
typedef enum {
    RIG_SCAN_NONE =     0,          /*!< '' No-op value */
    RIG_SCAN_MEM =      (1 << 0),   /*!< \c MEM -- Scan all memory channels */
    RIG_SCAN_SLCT =     (1 << 1),   /*!< \c SLCT -- Scan all selected memory channels */
    RIG_SCAN_PRIO =     (1 << 2),   /*!< \c PRIO -- Priority watch (mem or call channel) */
    RIG_SCAN_PROG =     (1 << 3),   /*!< \c PROG -- Programmed(edge) scan */
    RIG_SCAN_DELTA =    (1 << 4),   /*!< \c DELTA -- delta-f scan */
    RIG_SCAN_VFO =      (1 << 5),   /*!< \c VFO -- most basic scan */
    RIG_SCAN_PLT =      (1 << 6),   /*!< \c PLT -- Scan using pipelined tuning */
    RIG_SCAN_STOP =     (1 << 7)    /*!< \c STOP -- Stop scanning */
} scan_t;


/**
 * \brief configuration token
 */
typedef long hamlib_token_t;
#define token_t hamlib_token_t

/**
 * \brief configuration token not found
 */
#define RIG_CONF_END 0

/**
 * \brief parameter types
 *
 *   Used with configuration, parameter and extra-parm tables.
 *
 *   Current internal implementation
 *   NUMERIC: val.f or val.i
 *   COMBO: val.i, starting from 0.  Points to a table of strings or ASCII stored values.
 *   STRING: val.s or val.cs
 *   CHECKBUTTON: val.i 0/1
 *   BINARY: val.b
 */

/* strongly inspired from soundmodem. Thanks Thomas! */
enum rig_conf_e {
    RIG_CONF_STRING,        /*!<    String type */
    RIG_CONF_COMBO,         /*!<    Combo type */
    RIG_CONF_NUMERIC,       /*!<    Numeric type integer or real */
    RIG_CONF_CHECKBUTTON,   /*!<    on/off type */
    RIG_CONF_BUTTON,        /*!<    Button type */
    RIG_CONF_BINARY,        /*!<    Binary buffer type */
    RIG_CONF_INT            /*!<    Integer */
};

//! @cond Doxygen_Suppress
#define RIG_COMBO_MAX   16
#define RIG_BIN_MAX  80
//! @endcond

/**
 * \brief Configuration parameter structure.
 */
struct confparams {
    hamlib_token_t token;          /*!< Conf param token ID */
    const char *name;       /*!< Param name, no spaces allowed */
    const char *label;      /*!< Human readable label */
    const char *tooltip;    /*!< Hint on the parameter */
    const char *dflt;       /*!< Default value */
    enum rig_conf_e type;   /*!< Type of the parameter */
    union {                 /*!< */
        struct {            /*!< */
            float min;      /*!< Minimum value */
            float max;      /*!< Maximum value */
            float step;     /*!< Step */
        } n;                /*!< Numeric type */
        struct {            /*!< */
            const char *combostr[RIG_COMBO_MAX];    /*!< Combo list */
        } c;                /*!< Combo type */
    } u;                    /*!< Type union */
};


/**
 * \brief Announce
 *
 * Designate optional speech synthesizer.
 */
typedef enum {
    RIG_ANN_NONE =      0,              /*!< None */
    RIG_ANN_OFF =       RIG_ANN_NONE,   /*!< disable announces */
    RIG_ANN_FREQ =      (1 << 0),       /*!< Announce frequency */
    RIG_ANN_RXMODE =    (1 << 1),       /*!< Announce receive mode */
    RIG_ANN_CW =        (1 << 2),       /*!< CW */
    RIG_ANN_ENG =       (1 << 3),       /*!< English */
    RIG_ANN_JAP =       (1 << 4)        /*!< Japanese */
} ann_t;


/**
 * \brief Antenna typedef
 * \typedef ant_t
 */
/**
 * \brief Antenna number
 * \def RIG_ANT_NONE
 * No antenna set yet or unknown
 */
/**
 * \brief Antenna conversion macro
 * \def RIG_ANT_N
 * Convert antenna number to bit mask
 */
/**
 * \brief Macro for Ant#1
 * \def RIG_ANT_1
 */
/**
 * \brief Macro for Ant#2
 * \def RIG_ANT_2
 */
/**
 * \brief Macro for Ant#3
 * \def RIG_ANT_3
 */
/**
 * \brief Macro for Ant#4
 * \def RIG_ANT_4
 */
/**
 * \brief Macro for Ant#5
 * \def RIG_ANT_5
 */
/**
 * \brief Antenna is on whatever "current" means
 * \def RIG_ANT_CURR
 */
/**
 * \brief Macro for unknown antenna
 * \def RIG_ANT_UNKNOWN
 */
/**
 * \brief Maximum antenna#
 * \def RIG_ANT_MAX
 */
typedef unsigned int ant_t;

#define RIG_ANT_NONE    0
#define RIG_ANT_N(n)    ((ant_t)1<<(n))
#define RIG_ANT_1       RIG_ANT_N(0)
#define RIG_ANT_2       RIG_ANT_N(1)
#define RIG_ANT_3       RIG_ANT_N(2)
#define RIG_ANT_4       RIG_ANT_N(3)
#define RIG_ANT_5       RIG_ANT_N(4)
#define RIG_ANT_6       RIG_ANT_N(5)
#define RIG_ANT_7       RIG_ANT_N(6)
#define RIG_ANT_8       RIG_ANT_N(7)

#define RIG_ANT_UNKNOWN RIG_ANT_N(30)
#define RIG_ANT_CURR    RIG_ANT_N(31)

#define RIG_ANT_MAX 32


//! @cond Doxygen_Suppress
#define RIG_AGC_LAST 99999
//! @endcond

#if 1 // deprecated
/**
 * \brief Level display meters
 */
enum meter_level_e {
    RIG_METER_NONE =    0,          /*< No display meter */
    RIG_METER_SWR =     (1 << 0),   /*< Stationary Wave Ratio */
    RIG_METER_COMP =    (1 << 1),   /*< Compression level */
    RIG_METER_ALC =     (1 << 2),   /*< ALC */
    RIG_METER_IC =      (1 << 3),   /*< IC */
    RIG_METER_DB =      (1 << 4),   /*< DB */
    RIG_METER_PO =      (1 << 5),   /*< Power Out */
    RIG_METER_VDD =     (1 << 6),   /*< Final Amp Voltage */
    RIG_METER_TEMP =    (1 << 7)    /*< Final Amp Temperature */
};
#endif

/* METER level name strings — used in string tables and gran enum values */
#define RIG_METER_STRING_SWR   "SWR"
#define RIG_METER_STRING_COMP  "COMP"
#define RIG_METER_STRING_ALC   "ALC"
#define RIG_METER_STRING_IC    "IC"
#define RIG_METER_STRING_DB    "DB"
#define RIG_METER_STRING_PO    "PO"
#define RIG_METER_STRING_VDD   "VDD"
#define RIG_METER_STRING_TEMP  "TEMP"

/* METER enum pairs for gran_t.step.s (number=name format) */
#define RIG_METER_ENUM_SWR   "1=" RIG_METER_STRING_SWR
#define RIG_METER_ENUM_COMP  "2=" RIG_METER_STRING_COMP
#define RIG_METER_ENUM_ALC   "4=" RIG_METER_STRING_ALC
#define RIG_METER_ENUM_IC    "8=" RIG_METER_STRING_IC
#define RIG_METER_ENUM_DB    "16=" RIG_METER_STRING_DB
#define RIG_METER_ENUM_PO    "32=" RIG_METER_STRING_PO
#define RIG_METER_ENUM_VDD   "64=" RIG_METER_STRING_VDD
#define RIG_METER_ENUM_TEMP  "128=" RIG_METER_STRING_TEMP


/**
 * \brief Universal approach for passing values
 *
 * \sa rig_set_level(), rig_get_level(), rig_set_parm(), rig_get_parm()
 */
typedef union {
    signed int i;       /*!< Signed integer */
    unsigned int u;     /*!< Unsigned integer */
    float f;            /*!< Single precision float */
    char *s;            /*!< Pointer to char string */
    const char *cs;     /*!< Pointer to constant char string */
//! @cond Doxygen_Suppress
    struct {
        int l;          /*!< Length of data */
        unsigned char *d; /* Pointer to data buffer */
    } b;
//! @endcond
} value_t;


/**
 * \brief Rig Level Settings
 *
 * Various operating levels supported by a rig.\n
 * \c STRING used in rigctl
 *
 * \sa rig_parse_level(), rig_strlevel()
 */
typedef uint64_t rig_level_e;
#define RIG_LEVEL_NONE       0              /*!< '' -- No Level */
#define RIG_LEVEL_PREAMP     CONSTANT_64BIT_FLAG(0)       /*!< \c PREAMP -- Preamp, arg int (dB) */
#define RIG_LEVEL_ATT        CONSTANT_64BIT_FLAG(1)       /*!< \c ATT -- Attenuator, arg int (dB) */
#define RIG_LEVEL_VOXDELAY   CONSTANT_64BIT_FLAG(2)       /*!< \c VOXDELAY -- VOX delay, arg int (tenth of seconds) */
#define RIG_LEVEL_AF         CONSTANT_64BIT_FLAG(3)       /*!< \c AF -- Volume, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_RF         CONSTANT_64BIT_FLAG(4)       /*!< \c RF -- RF gain (not TX power) arg float [0.0 ... 1.0] */
#define RIG_LEVEL_SQL        CONSTANT_64BIT_FLAG(5)       /*!< \c SQL -- Squelch, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_IF         CONSTANT_64BIT_FLAG(6)       /*!< \c IF shift -- IF, arg int (+/-Hz) */
#define RIG_LEVEL_APF        CONSTANT_64BIT_FLAG(7)       /*!< \c APF -- Audio Peak Filter, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_NR         CONSTANT_64BIT_FLAG(8)       /*!< \c NR -- Noise Reduction, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_PBT_IN     CONSTANT_64BIT_FLAG(9)       /*!< \c PBT_IN -- Twin PBT (inside) arg float [0.0 ... 1.0] */
#define RIG_LEVEL_PBT_OUT    CONSTANT_64BIT_FLAG(10)      /*!< \c PBT_OUT -- Twin PBT (outside) arg float [0.0 ... 1.0] */
#define RIG_LEVEL_CWPITCH    CONSTANT_64BIT_FLAG(11)      /*!< \c CWPITCH -- CW pitch, arg int (Hz) */
#define RIG_LEVEL_RFPOWER    CONSTANT_64BIT_FLAG(12)      /*!< \c RFPOWER -- RF Power, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_MICGAIN    CONSTANT_64BIT_FLAG(13)      /*!< \c MICGAIN -- MIC Gain, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_KEYSPD     CONSTANT_64BIT_FLAG(14)      /*!< \c KEYSPD -- Key Speed, arg int (WPM) */
#define RIG_LEVEL_NOTCHF     CONSTANT_64BIT_FLAG(15)      /*!< \c NOTCHF -- Notch Freq., arg int (Hz) */
#define RIG_LEVEL_COMP       CONSTANT_64BIT_FLAG(16)      /*!< \c COMP -- Compressor, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_AGC        CONSTANT_64BIT_FLAG(17)      /*!< \c AGC -- AGC, arg int (see enum #agc_level_e) */
#define RIG_LEVEL_BKINDL     CONSTANT_64BIT_FLAG(18)      /*!< \c BKINDL -- BKin Delay, arg int (tenth of dots) */
#define RIG_LEVEL_BALANCE    CONSTANT_64BIT_FLAG(19)      /*!< \c BAL -- Balance (Dual Watch) arg float [0.0 ... 1.0] */
#define RIG_LEVEL_METER      CONSTANT_64BIT_FLAG(20)      /*!< \c METER -- Display meter, arg int (see enum #meter_level_e) */
#define RIG_LEVEL_VOXGAIN    CONSTANT_64BIT_FLAG(21)      /*!< \c VOXGAIN -- VOX gain level, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_ANTIVOX    CONSTANT_64BIT_FLAG(22)      /*!< \c ANTIVOX -- anti-VOX level, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_SLOPE_LOW  CONSTANT_64BIT_FLAG(23)      /*!< \c SLOPE_LOW -- Slope tune, low frequency cut, arg int (Hz) */
#define RIG_LEVEL_SLOPE_HIGH CONSTANT_64BIT_FLAG(24)      /*!< \c SLOPE_HIGH -- Slope tune, high frequency cut, arg int (Hz) */
#define RIG_LEVEL_BKIN_DLYMS CONSTANT_64BIT_FLAG(25)      /*!< \c BKIN_DLYMS -- BKin Delay, arg int Milliseconds */

    /*!< Some of these are not settable after this point */
#define RIG_LEVEL_RAWSTR     CONSTANT_64BIT_FLAG(26)      /*!< \c RAWSTR -- Raw (A/D) value for signal strength, specific to each rig, arg int */
//#define RIG_LEVEL_SQLSTAT    CONSTANT_64BIT_FLAG(27)      /*!< \c SQLSTAT -- SQL status, arg int (open=1/closed=0). Deprecated, use get_dcd instead */
#define RIG_LEVEL_SWR        CONSTANT_64BIT_FLAG(28)      /*!< \c SWR -- SWR, arg float [0.0 ... infinite] */
#define RIG_LEVEL_ALC        CONSTANT_64BIT_FLAG(29)      /*!< \c ALC -- ALC, arg float */
#define RIG_LEVEL_STRENGTH   CONSTANT_64BIT_FLAG(30)      /*!< \c STRENGTH -- Effective (calibrated) signal strength relative to S9, arg int (dB) */
    /* RIG_LEVEL_BWC        (1<<31) */        /*!< Bandwidth Control, arg int (Hz) */
#define RIG_LEVEL_RFPOWER_METER  CONSTANT_64BIT_FLAG(32)      /*!< \c RFPOWER_METER -- RF power output meter, arg float [0.0 ... 1.0] (percentage of maximum power) */
#define RIG_LEVEL_COMP_METER   CONSTANT_64BIT_FLAG(33)      /*!< \c COMP_METER -- Audio output level compression meter, arg float (dB) */
#define RIG_LEVEL_VD_METER     CONSTANT_64BIT_FLAG(34)      /*!< \c VD_METER -- Input voltage level meter, arg float (V, volts) */
#define RIG_LEVEL_ID_METER     CONSTANT_64BIT_FLAG(35)      /*!< \c ID_METER -- Current draw meter, arg float (A, amperes) */

#define RIG_LEVEL_NOTCHF_RAW   CONSTANT_64BIT_FLAG(36)      /*!< \c NOTCHF_RAW -- Notch Freq., arg float [0.0 ... 1.0] */
#define RIG_LEVEL_MONITOR_GAIN CONSTANT_64BIT_FLAG(37)      /*!< \c MONITOR_GAIN -- Monitor gain (level for monitoring of transmitted audio) arg float [0.0 ... 1.0] */
#define RIG_LEVEL_NB           CONSTANT_64BIT_FLAG(38)      /*!< \c NB -- Noise Blanker level, arg float [0.0 ... 1.0] */
#define RIG_LEVEL_RFPOWER_METER_WATTS  CONSTANT_64BIT_FLAG(39)      /*!< \c RFPOWER_METER_WATTS -- RF power output meter, arg float [0.0 ... MAX] (output power in watts) */
#define RIG_LEVEL_SPECTRUM_MODE        CONSTANT_64BIT_FLAG(40)      /*!< \c SPECTRUM_MODE -- Spectrum scope mode, arg int (see enum #rig_spectrum_mode_e). Supported modes defined in rig caps. */
#define RIG_LEVEL_SPECTRUM_SPAN        CONSTANT_64BIT_FLAG(41)      /*!< \c SPECTRUM_SPAN -- Spectrum scope span in center mode, arg int (Hz). Supported spans defined in rig caps. */
#define RIG_LEVEL_SPECTRUM_EDGE_LOW    CONSTANT_64BIT_FLAG(42)      /*!< \c SPECTRUM_EDGE_LOW -- Spectrum scope low edge in fixed mode, arg int (Hz) */
#define RIG_LEVEL_SPECTRUM_EDGE_HIGH   CONSTANT_64BIT_FLAG(43)      /*!< \c SPECTRUM_EDGE_HIGH -- Spectrum scope high edge in fixed mode, arg int (Hz) */
#define RIG_LEVEL_SPECTRUM_SPEED       CONSTANT_64BIT_FLAG(44)      /*!< \c SPECTRUM_SPEED -- Spectrum scope update speed, arg int (highest is fastest, define rig-specific granularity) */
#define RIG_LEVEL_SPECTRUM_REF         CONSTANT_64BIT_FLAG(45)      /*!< \c SPECTRUM_REF -- Spectrum scope reference display level, arg float (dB, define rig-specific granularity) */
#define RIG_LEVEL_SPECTRUM_AVG         CONSTANT_64BIT_FLAG(46)      /*!< \c SPECTRUM_AVG -- Spectrum scope averaging mode, arg int (see struct rig_spectrum_avg_mode). Supported averaging modes defined in rig caps. */
#define RIG_LEVEL_SPECTRUM_ATT         CONSTANT_64BIT_FLAG(47)      /*!< \c SPECTRUM_ATT -- Spectrum scope attenuator, arg int (dB). Supported attenuator values defined in rig caps. */
#define RIG_LEVEL_TEMP_METER           CONSTANT_64BIT_FLAG(48)      /*!< \c TEMP_METER -- arg float (C, centigrade) */
#define RIG_LEVEL_BAND_SELECT          CONSTANT_64BIT_FLAG(49)      /*!< \c BAND_SELECT -- arg enum BAND_ENUM */
#define RIG_LEVEL_USB_AF               CONSTANT_64BIT_FLAG(50)      /*!< \c ACC/USB AF output level */
#define RIG_LEVEL_USB_AF_INPUT         CONSTANT_64BIT_FLAG(51)      /*!< \c ACC/USB AF input level */
#define RIG_LEVEL_AGC_TIME             CONSTANT_64BIT_FLAG(52)      /*!< \c AGC_TIME -- in seconds, rig dependent */
#define RIG_LEVEL_SPECTRUM_EDGE_LOW_KHZ  CONSTANT_64BIT_FLAG(53)  /*!< \c SPECTRUM_EDGE_LOW_KHZ -- Fixed scope low edge, arg int (kHz) */
#define RIG_LEVEL_SPECTRUM_EDGE_HIGH_KHZ CONSTANT_64BIT_FLAG(54)  /*!< \c SPECTRUM_EDGE_HIGH_KHZ -- Fixed scope high edge, arg int (kHz) */
#define RIG_LEVEL_53           RIG_LEVEL_SPECTRUM_EDGE_LOW_KHZ
#define RIG_LEVEL_54           RIG_LEVEL_SPECTRUM_EDGE_HIGH_KHZ
#define RIG_LEVEL_55           CONSTANT_64BIT_FLAG(55)      /*!< \c Future use */
#define RIG_LEVEL_56           CONSTANT_64BIT_FLAG(56)      /*!< \c Future use */
#define RIG_LEVEL_57           CONSTANT_64BIT_FLAG(57)      /*!< \c Future use */
#define RIG_LEVEL_58           CONSTANT_64BIT_FLAG(58)      /*!< \c Future use */
#define RIG_LEVEL_59           CONSTANT_64BIT_FLAG(59)      /*!< \c Future use */
#define RIG_LEVEL_60           CONSTANT_64BIT_FLAG(60)      /*!< \c Future use */
#define RIG_LEVEL_61           CONSTANT_64BIT_FLAG(61)      /*!< \c Future use */
#define RIG_LEVEL_62           CONSTANT_64BIT_FLAG(62)      /*!< \c Future use */
#define RIG_LEVEL_63           CONSTANT_64BIT_FLAG(63)      /*!< \c Future use */

//! @cond Doxygen_Suppress
#define RIG_LEVEL_FLOAT_LIST (RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_SQL|RIG_LEVEL_APF|RIG_LEVEL_NR|RIG_LEVEL_PBT_IN|RIG_LEVEL_PBT_OUT|RIG_LEVEL_RFPOWER|RIG_LEVEL_MICGAIN|RIG_LEVEL_COMP|RIG_LEVEL_BALANCE|RIG_LEVEL_SWR|RIG_LEVEL_ALC|RIG_LEVEL_VOXGAIN|RIG_LEVEL_ANTIVOX|RIG_LEVEL_RFPOWER_METER|RIG_LEVEL_RFPOWER_METER_WATTS|RIG_LEVEL_COMP_METER|RIG_LEVEL_VD_METER|RIG_LEVEL_ID_METER|RIG_LEVEL_NOTCHF_RAW|RIG_LEVEL_MONITOR_GAIN|RIG_LEVEL_NB|RIG_LEVEL_SPECTRUM_REF|RIG_LEVEL_TEMP_METER|RIG_LEVEL_USB_AF|RIG_LEVEL_USB_AF_INPUT|RIG_LEVEL_AGC_TIME)

#define RIG_LEVEL_READONLY_LIST (RIG_LEVEL_SWR|RIG_LEVEL_ALC|RIG_LEVEL_STRENGTH|RIG_LEVEL_RAWSTR|RIG_LEVEL_COMP_METER|RIG_LEVEL_VD_METER|RIG_LEVEL_ID_METER|RIG_LEVEL_TEMP_METER|RIG_LEVEL_RFPOWER_METER|RIG_LEVEL_RFPOWER_METER_WATTS)

#define RIG_LEVEL_IS_FLOAT(l) ((l)&RIG_LEVEL_FLOAT_LIST)
#define RIG_LEVEL_ENUM_LIST (RIG_LEVEL_AGC|RIG_LEVEL_METER)
#define RIG_LEVEL_IS_ENUM(l) ((l)&RIG_LEVEL_ENUM_LIST)
#define RIG_LEVEL_STRING_LIST (0)
#define RIG_LEVEL_IS_STRING(l) ((l)&RIG_LEVEL_STRING_LIST)
#define RIG_LEVEL_SET(l) ((l)&~RIG_LEVEL_READONLY_LIST)
//! @endcond


/**
 * \brief Rig Parameters
 *
 * Parameters are settings that are not VFO specific.\n
 * \c STRING used in rigctl
 *
 * \sa rig_parse_parm(), rig_strparm()
 */
enum rig_parm_e {
    RIG_PARM_NONE =         0,          /*!< '' -- No Parm */
    RIG_PARM_ANN =          (1 << 0),   /*!< \c ANN -- "Announce" level, see #ann_t */
    RIG_PARM_APO =          (1 << 1),   /*!< \c APO -- Auto power off, int in minute */
    RIG_PARM_BACKLIGHT =    (1 << 2),   /*!< \c BACKLIGHT -- LCD light, float [0.0 ... 1.0] */
    RIG_PARM_BEEP =         (1 << 4),   /*!< \c BEEP -- Beep on keypressed, int (0,1) */
    RIG_PARM_TIME =         (1 << 5),   /*!< \c TIME -- hh:mm:ss, int in seconds from 00:00:00 */
    RIG_PARM_BAT =          (1 << 6),   /*!< \c BAT -- battery level, float [0.0 ... 1.0] */
    RIG_PARM_KEYLIGHT =     (1 << 7),   /*!< \c KEYLIGHT -- Button backlight, on/off */
    RIG_PARM_SCREENSAVER =  (1 << 8),   /*!< \c SCREENSAVER -- rig specific timeouts */
    RIG_PARM_AFIF =         (1 << 9),   /*!< \c AFIF for USB -- 0=AF audio, 1=IF audio -- see IC-7300/9700/705 */
    RIG_PARM_BANDSELECT =   (1 << 10),  /*!< \c BANDSELECT -- e.g. BAND160M, BAND80M, BAND70CM, BAND2CM */
    RIG_PARM_KEYERTYPE =    (1 << 11),  /*!< \c KEYERTYPE -- Has multiple Morse keyer types, see #rig_keyertype_e */
    RIG_PARM_AFIF_LAN =     (1 << 12),  /*!< \c AFIF for LAN -- 0=AF audio , 1=IF audio -- see IC-9700 */
    RIG_PARM_AFIF_WLAN =    (1 << 13),  /*!< \c AFIF_WLAN -- 0=AF audio, 1=IF audio -- see IC-705 */
    RIG_PARM_AFIF_ACC =     (1 << 14)   /*!< \c AFIF_ACC -- 0=AF audio, 1=IF audio -- see IC-9700 */
};

enum rig_keyertype_e {
    RIG_KEYERTYPE_STRAIGHT = 0,
    RIG_KEYERTYPE_BUG      = (1 << 0),
    RIG_KEYERTYPE_PADDLE   = (1 << 1),
    RIG_KEYERTYPE_UNKNOWN  = (1 << 2)
};

/**
 * \brief Rig Cookie enumerations
 *
 * Cookies are used for a client to request exclusive control of the rig until the client releases the cookie
 * Cookies will expire after 1 second unless renewed
 * Normal flow would be cookie=rig_cookie(NULL, RIG_COOKIE_GET), rig op, rig_cookie(cookie, RIG_COOKIE_RENEW), rig op, etc....
 *
 */
enum cookie_e {
    RIG_COOKIE_GET,     /*!< Setup a cookie */
    RIG_COOKIE_RELEASE, /*!< Release a cookie */
    RIG_COOKIE_RENEW,   /*!< Renew a cookie */
};

/**
 * \brief Multicast data items
 * 3 different data item can be included in the multicast JSON
 */
//TODO:  Shouldn't this be a mask{1, 2, 4}, not integers{1, 2, 3}???
enum multicast_item_e {
    RIG_MULTICAST_POLL,         // hamlib will be polling the rig for all rig items
    RIG_MULTICAST_TRANSCEIVE,   // transceive will be turned on and processed
    RIG_MULTICAST_SPECTRUM      // spectrum data will be included
};

//! @cond Doxygen_Suppress
#define RIG_PARM_FLOAT_LIST (RIG_PARM_BACKLIGHT|RIG_PARM_BAT|RIG_PARM_KEYLIGHT|RIG_PARM_BACKLIGHT)
#define RIG_PARM_STRING_LIST (RIG_PARM_BANDSELECT|RIG_PARM_KEYERTYPE)
#define RIG_PARM_READONLY_LIST (RIG_PARM_BAT)

#define RIG_PARM_IS_FLOAT(l) ((l)&RIG_PARM_FLOAT_LIST)
#define RIG_PARM_IS_STRING(l) ((l)&RIG_PARM_STRING_LIST)
#define RIG_PARM_ENUM_LIST (0)
#define RIG_PARM_IS_ENUM(l) ((l)&RIG_PARM_ENUM_LIST)
#define RIG_PARM_SET(l) ((l)&~RIG_PARM_READONLY_LIST)
//! @endcond

/**
 * \brief Setting bit mask.
 *
 * This can be a func, a level or a parm.
 * Each bit designates one of them.
 */
typedef uint64_t setting_t;

/**
 * \brief Maximum # of rig settings
 *
 */
#define RIG_SETTING_MAX 64

/**
 * \brief Transceive mode
 * The rig notifies the host of any event, like freq changed, mode changed, etc.
 * \def RIG_TRN_OFF
 * \deprecated
 * Turn it off
 * \brief Transceive mode
 * \def RIG_TRN_RIG
 * \deprecated
 * RIG_TRN_RIG means the rig acts asynchronously
 * \brief Transceive mode
 * \def RIG_TRN_POLL
 * \deprecated
 * RIG_TRN_POLL means we have to poll the rig
 *
 */
#define RIG_TRN_OFF 0
#define RIG_TRN_RIG 1
#define RIG_TRN_POLL 2


/**
 * \brief Rig Function Settings
 *
 * Various operating functions supported by a rig.\n
 * \c STRING used in rigctl/rigctld
 *
 * \sa rig_parse_func(), rig_strfunc()
 */
/*
 * The C standard dictates that an enum constant is a 32 bit signed integer.
 * Setting a constant's bit 31 created a negative value that on amd64 had the
 * upper 32 bits set as well when assigned to the misc.c:rig_func_str structure.
 * This caused misc.c:rig_strfunc() to fail its comparison for RIG_FUNC_XIT
 * on amd64 (x86_64).  To use bit 31 as an unsigned long, preprocessor macros
 * have been used instead as a 'const unsigned long' which cannot be used to
 * initialize the rig_func_str.func members.  TNX KA6MAL, AC6SL.  - N0NB
 */
#define RIG_FUNC_NONE       0                          /*!< '' -- No Function */
#define RIG_FUNC_FAGC       CONSTANT_64BIT_FLAG (0)    /*!< \c FAGC -- Fast AGC */
#define RIG_FUNC_NB         CONSTANT_64BIT_FLAG (1)    /*!< \c NB -- Noise Blanker */
#define RIG_FUNC_COMP       CONSTANT_64BIT_FLAG (2)    /*!< \c COMP -- Speech Compression */
#define RIG_FUNC_VOX        CONSTANT_64BIT_FLAG (3)    /*!< \c VOX -- Voice Operated Relay */
#define RIG_FUNC_TONE       CONSTANT_64BIT_FLAG (4)    /*!< \c TONE -- CTCSS Tone TX */
#define RIG_FUNC_TSQL       CONSTANT_64BIT_FLAG (5)    /*!< \c TSQL -- CTCSS Activate/De-activate RX */
#define RIG_FUNC_SBKIN      CONSTANT_64BIT_FLAG (6)    /*!< \c SBKIN -- Semi Break-in (CW mode) */
#define RIG_FUNC_FBKIN      CONSTANT_64BIT_FLAG (7)    /*!< \c FBKIN -- Full Break-in (CW mode) */
#define RIG_FUNC_ANF        CONSTANT_64BIT_FLAG (8)    /*!< \c ANF -- Automatic Notch Filter (DSP) */
#define RIG_FUNC_NR         CONSTANT_64BIT_FLAG (9)    /*!< \c NR -- Noise Reduction (DSP) */
#define RIG_FUNC_AIP        CONSTANT_64BIT_FLAG (10)   /*!< \c AIP -- RF pre-amp (AIP on Kenwood, IPO on Yaesu, etc.) */
#define RIG_FUNC_APF        CONSTANT_64BIT_FLAG (11)   /*!< \c APF -- Audio Peak Filter */
#define RIG_FUNC_MON        CONSTANT_64BIT_FLAG (12)   /*!< \c MON -- Monitor transmitted signal */
#define RIG_FUNC_MN         CONSTANT_64BIT_FLAG (13)   /*!< \c MN -- Manual Notch */
#define RIG_FUNC_RF         CONSTANT_64BIT_FLAG (14)   /*!< \c RF -- RTTY Filter */
#define RIG_FUNC_ARO        CONSTANT_64BIT_FLAG (15)   /*!< \c ARO -- Auto Repeater Offset */
#define RIG_FUNC_LOCK       CONSTANT_64BIT_FLAG (16)   /*!< \c LOCK -- Lock */
#define RIG_FUNC_MUTE       CONSTANT_64BIT_FLAG (17)   /*!< \c MUTE -- Mute */
#define RIG_FUNC_VSC        CONSTANT_64BIT_FLAG (18)   /*!< \c VSC -- Voice Scan Control */
#define RIG_FUNC_REV        CONSTANT_64BIT_FLAG (19)   /*!< \c REV -- Reverse transmit and receive frequencies */
#define RIG_FUNC_SQL        CONSTANT_64BIT_FLAG (20)   /*!< \c SQL -- Turn Squelch Monitor on/off */
#define RIG_FUNC_ABM        CONSTANT_64BIT_FLAG (21)   /*!< \c ABM -- Auto Band Mode */
#define RIG_FUNC_BC         CONSTANT_64BIT_FLAG (22)   /*!< \c BC -- Beat Canceller */
#define RIG_FUNC_MBC        CONSTANT_64BIT_FLAG (23)   /*!< \c MBC -- Manual Beat Canceller */
#define RIG_FUNC_RIT        CONSTANT_64BIT_FLAG (24)   /*!< \c RIT -- Receiver Incremental Tuning */
#define RIG_FUNC_AFC        CONSTANT_64BIT_FLAG (25)   /*!< \c AFC -- Auto Frequency Control ON/OFF */
#define RIG_FUNC_SATMODE    CONSTANT_64BIT_FLAG (26)   /*!< \c SATMODE -- Satellite mode ON/OFF */
#define RIG_FUNC_SCOPE      CONSTANT_64BIT_FLAG (27)   /*!< \c SCOPE -- Simple bandscope ON/OFF */
#define RIG_FUNC_RESUME     CONSTANT_64BIT_FLAG (28)   /*!< \c RESUME -- Scan auto-resume */
#define RIG_FUNC_TBURST     CONSTANT_64BIT_FLAG (29)   /*!< \c TBURST -- 1750 Hz tone burst */
#define RIG_FUNC_TUNER      CONSTANT_64BIT_FLAG (30)   /*!< \c TUNER -- Enable automatic tuner */
#define RIG_FUNC_XIT        CONSTANT_64BIT_FLAG (31)   /*!< \c XIT -- Transmitter Incremental Tuning */
#ifndef SWIGLUAHIDE
/* Hide the top 32 bits from the old Lua binding as they can't be represented */
#define RIG_FUNC_NB2        CONSTANT_64BIT_FLAG (32)   /*!< \c NB2 -- 2nd Noise Blanker */
#define RIG_FUNC_CSQL       CONSTANT_64BIT_FLAG (33)   /*!< \c CSQL -- DCS Squelch setting */
#define RIG_FUNC_AFLT       CONSTANT_64BIT_FLAG (34)   /*!< \c AFLT -- AF Filter setting */
#define RIG_FUNC_ANL        CONSTANT_64BIT_FLAG (35)   /*!< \c ANL -- Noise limiter setting */
#define RIG_FUNC_BC2        CONSTANT_64BIT_FLAG (36)   /*!< \c BC2 -- 2nd Beat Cancel */
#define RIG_FUNC_DUAL_WATCH CONSTANT_64BIT_FLAG (37)   /*!< \c DUAL_WATCH -- Dual Watch / Sub Receiver */
#define RIG_FUNC_DIVERSITY  CONSTANT_64BIT_FLAG (38)   /*!< \c DIVERSITY -- Diversity receive */
#define RIG_FUNC_DSQL       CONSTANT_64BIT_FLAG (39)   /*!< \c DSQL -- Digital modes squelch */
#define RIG_FUNC_SCEN       CONSTANT_64BIT_FLAG (40)   /*!< \c SCEN -- scrambler/encryption */
#define RIG_FUNC_SLICE      CONSTANT_64BIT_FLAG (41)   /*!< \c SLICE -- Rig slice selection -- Flex */
#define RIG_FUNC_TRANSCEIVE CONSTANT_64BIT_FLAG (42)   /*!< \c TRANSCEIVE -- Send radio state changes automatically ON/OFF */
#define RIG_FUNC_SPECTRUM   CONSTANT_64BIT_FLAG (43)   /*!< \c SPECTRUM -- Spectrum scope data output ON/OFF */
#define RIG_FUNC_SPECTRUM_HOLD CONSTANT_64BIT_FLAG (44)   /*!< \c SPECTRUM_HOLD -- Pause spectrum scope updates ON/OFF */
#define RIG_FUNC_SEND_MORSE CONSTANT_64BIT_FLAG (45)   /*!< \c SEND_MORSE -- Send specified characters using CW */
#define RIG_FUNC_SEND_VOICE_MEM CONSTANT_64BIT_FLAG (46)   /*!< \c SEND_VOICE_MEM -- Transmit in SSB message stored in memory */
#define RIG_FUNC_OVF_STATUS CONSTANT_64BIT_FLAG (47)   /*!< \c OVF_STATUS -- Read overflow status 0=Off, 1=On */
#define RIG_FUNC_SYNC       CONSTANT_64BIT_FLAG (48)   /*!< \c Synchronize VFOs -- Yaesu FTDX101 SY cmd, IC-7610 "Tracking" */
#define RIG_FUNC_BIT49      CONSTANT_64BIT_FLAG (49)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT50      CONSTANT_64BIT_FLAG (50)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT51      CONSTANT_64BIT_FLAG (51)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT52      CONSTANT_64BIT_FLAG (52)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT53      CONSTANT_64BIT_FLAG (53)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT54      CONSTANT_64BIT_FLAG (54)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT55      CONSTANT_64BIT_FLAG (55)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT56      CONSTANT_64BIT_FLAG (56)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT57      CONSTANT_64BIT_FLAG (57)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT58      CONSTANT_64BIT_FLAG (58)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT59      CONSTANT_64BIT_FLAG (59)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT60      CONSTANT_64BIT_FLAG (60)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT61      CONSTANT_64BIT_FLAG (61)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT62      CONSTANT_64BIT_FLAG (62)   /*!< \c available for future RIG_FUNC items */
#define RIG_FUNC_BIT63      CONSTANT_64BIT_FLAG (63)   /*!< \c available for future RIG_FUNC items */
/* 63 is this highest bit number that can be used */
#endif

/**
 * \brief power unit macros
 * \def mW
 * Converts a power level integer to milliwatts.  This is limited to 2
 * megawatts on 32 bit systems.
 */
#define mW(p)       ((int)(p))
/**
 * \brief power unit macros
 * \def Watts
 *
 * Converts a power level integer to watts.  This is limited to 2
 * gigawatts on 32 bit systems.
 */
#define Watts(p)    ((int)((p)*1000))
/**
 * \brief power unit macros
 * \def W
 *
 * Same as Watts for the person who is too lazy to type Watts :-)
 */
#define W(p)        Watts(p)
#if 0 // deprecating kW macro as this doesn't make sense
/**
 * \brief power unit macros
 * \def kW
 *
 * Same as Watts for the person who is too lazy to type Watts :-)
 */
#define kW(p)       ((int)((p)*1000000L))
#endif


/**
 * \brief Radio mode
 *
 * Various modes supported by a rig.\n
 * \c STRING used in rigctl
 *
 * \sa rig_parse_mode(), rig_strrmode()
 * TODO: Add new 8600 modes to rig2icom_mode() and icom2rig_mode() in frame.c
 */
typedef uint64_t rmode_t;

#define    RIG_MODE_NONE      0                         /*!< '' -- None */
#define    RIG_MODE_AM        CONSTANT_64BIT_FLAG (0)   /*!< \c AM -- Amplitude Modulation */
#define    RIG_MODE_CW        CONSTANT_64BIT_FLAG (1)   /*!< \c CW -- CW "normal" sideband */
#define    RIG_MODE_USB       CONSTANT_64BIT_FLAG (2)   /*!< \c USB -- Upper Side Band */
#define    RIG_MODE_LSB       CONSTANT_64BIT_FLAG (3)   /*!< \c LSB -- Lower Side Band */
#define    RIG_MODE_RTTY      CONSTANT_64BIT_FLAG (4)   /*!< \c RTTY -- Radio Teletype */
#define    RIG_MODE_FM        CONSTANT_64BIT_FLAG (5)   /*!< \c FM -- "narrow" band FM */
#define    RIG_MODE_WFM       CONSTANT_64BIT_FLAG (6)   /*!< \c WFM -- broadcast wide FM */
#define    RIG_MODE_CWR       CONSTANT_64BIT_FLAG (7)   /*!< \c CWR -- CW "reverse" sideband */
#define    RIG_MODE_RTTYR     CONSTANT_64BIT_FLAG (8)   /*!< \c RTTYR -- RTTY "reverse" sideband */
#define    RIG_MODE_AMS       CONSTANT_64BIT_FLAG (9)   /*!< \c AMS -- Amplitude Modulation Synchronous */
#define    RIG_MODE_PKTLSB    CONSTANT_64BIT_FLAG (10)  /*!< \c PKTLSB -- Packet/Digital LSB mode (dedicated port) */
#define    RIG_MODE_PKTUSB    CONSTANT_64BIT_FLAG (11)  /*!< \c PKTUSB -- Packet/Digital USB mode (dedicated port) */
#define    RIG_MODE_PKTFM     CONSTANT_64BIT_FLAG (12)  /*!< \c PKTFM -- Packet/Digital FM mode (dedicated port) */
#define    RIG_MODE_ECSSUSB   CONSTANT_64BIT_FLAG (13)  /*!< \c ECSSUSB -- Exalted Carrier Single Sideband USB */
#define    RIG_MODE_ECSSLSB   CONSTANT_64BIT_FLAG (14)  /*!< \c ECSSLSB -- Exalted Carrier Single Sideband LSB */
#define    RIG_MODE_FAX       CONSTANT_64BIT_FLAG (15)  /*!< \c FAX -- Facsimile Mode */
#define    RIG_MODE_SAM       CONSTANT_64BIT_FLAG (16)  /*!< \c SAM -- Synchronous AM double sideband */
#define    RIG_MODE_SAL       CONSTANT_64BIT_FLAG (17)  /*!< \c SAL -- Synchronous AM lower sideband */
#define    RIG_MODE_SAH       CONSTANT_64BIT_FLAG (18)  /*!< \c SAH -- Synchronous AM upper (higher) sideband */
#define    RIG_MODE_DSB       CONSTANT_64BIT_FLAG (19)  /*!< \c DSB -- Double sideband suppressed carrier */
#define    RIG_MODE_FMN       CONSTANT_64BIT_FLAG (21)  /*!< \c FMN -- FM Narrow Kenwood ts990s */
#define    RIG_MODE_PKTAM     CONSTANT_64BIT_FLAG (22)  /*!< \c PKTAM -- Packet/Digital AM mode e.g. IC7300 */
#define    RIG_MODE_P25       CONSTANT_64BIT_FLAG (23)  /*!< \c P25 -- APCO/P25 VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_DSTAR     CONSTANT_64BIT_FLAG (24)  /*!< \c D-Star -- VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_DPMR      CONSTANT_64BIT_FLAG (25)  /*!< \c dPMR -- digital PMR, VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_NXDNVN    CONSTANT_64BIT_FLAG (26)  /*!< \c NXDN-VN -- VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_NXDN_N    CONSTANT_64BIT_FLAG (27)  /*!< \c NXDN-N -- VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_DCR       CONSTANT_64BIT_FLAG (28)  /*!< \c DCR -- VHF,UHF digital mode IC-R8600 */
#define    RIG_MODE_AMN       CONSTANT_64BIT_FLAG (29)  /*!< \c AM-N -- Narrow band AM mode IC-R30 */
#define    RIG_MODE_PSK       CONSTANT_64BIT_FLAG (30)  /*!< \c PSK - Kenwood PSK and others */
#define    RIG_MODE_PSKR      CONSTANT_64BIT_FLAG (31)  /*!< \c PSKR - Kenwood PSKR and others */
#ifndef SWIGLUAHIDE
/* hide the top 32 bits from the Lua binding as they will not work */
#define    RIG_MODE_DD        CONSTANT_64BIT_FLAG (32)  /*!< \c DD Mode IC-9700 */
#define    RIG_MODE_C4FM      CONSTANT_64BIT_FLAG (33)  /*!< \c Yaesu C4FM mode */
#define    RIG_MODE_PKTFMN    CONSTANT_64BIT_FLAG (34)  /*!< \c Yaesu DATA-FM-N */
#define    RIG_MODE_SPEC      CONSTANT_64BIT_FLAG (35)  /*!< \c Unfiltered as in PowerSDR */
#define    RIG_MODE_CWN       CONSTANT_64BIT_FLAG (36)  /*!< \c CWN -- Narrow band CW (FT-736R) */
#define    RIG_MODE_IQ        CONSTANT_64BIT_FLAG (37)  /*!< \c IQ mode for a couple of kit rigs */
#define    RIG_MODE_ISBUSB    CONSTANT_64BIT_FLAG (38)  /*!< \c ISB mode monitoring USB */
#define    RIG_MODE_ISBLSB    CONSTANT_64BIT_FLAG (39)  /*!< \c ISB mode monitoring LSB */
#define    RIG_MODE_USBD1     CONSTANT_64BIT_FLAG (40)  /*!< \c USB-D1 for some rigs */
#define    RIG_MODE_USBD2     CONSTANT_64BIT_FLAG (41)  /*!< \c USB-D2 for some rigs */
#define    RIG_MODE_USBD3     CONSTANT_64BIT_FLAG (42)  /*!< \c USB-D3 for some rigs */
#define    RIG_MODE_LSBD1     CONSTANT_64BIT_FLAG (43)  /*!< \c LSB-D1 for some rigs */
#define    RIG_MODE_LSBD2     CONSTANT_64BIT_FLAG (44)  /*!< \c LSB-D2 for some rigs */
#define    RIG_MODE_LSBD3     CONSTANT_64BIT_FLAG (45)  /*!< \c LSB-D3 for some rigs */
#define    RIG_MODE_WFMS      CONSTANT_64BIT_FLAG (46)  /*!< \c broadcast wide FM stereo for some rigs */
#define    RIG_MODE_BIT47     CONSTANT_64BIT_FLAG (47)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT48     CONSTANT_64BIT_FLAG (48)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT49     CONSTANT_64BIT_FLAG (49)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT50     CONSTANT_64BIT_FLAG (50)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT51     CONSTANT_64BIT_FLAG (51)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT52     CONSTANT_64BIT_FLAG (52)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT53     CONSTANT_64BIT_FLAG (53)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT54     CONSTANT_64BIT_FLAG (54)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT55     CONSTANT_64BIT_FLAG (55)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT56     CONSTANT_64BIT_FLAG (56)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT57     CONSTANT_64BIT_FLAG (57)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT58     CONSTANT_64BIT_FLAG (58)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT59     CONSTANT_64BIT_FLAG (59)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT60     CONSTANT_64BIT_FLAG (60)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT61     CONSTANT_64BIT_FLAG (61)  /*!< \c reserved for future expansion */
#define    RIG_MODE_BIT62     CONSTANT_64BIT_FLAG (62)  /*!< \c reserved for future expansion */
#define    RIG_MODE_TESTS_MAX CONSTANT_64BIT_FLAG (63)  /*!< \c last bit available for 64-bit enum MUST ALWAYS BE LAST, Max Count for dumpcaps.c */
#define    RIG_MODE_ALL       (0xffffffff) /*!< any mode constant */
#endif

/**
 * \brief macro for backends, not to be used by rig_set_mode et al.
 */
#define RIG_MODE_SSB    (RIG_MODE_USB|RIG_MODE_LSB)

/**
 * \brief macro for backends, not to be used by rig_set_mode et al.
 */
#define RIG_MODE_PKTSSB (RIG_MODE_PKTUSB|RIG_MODE_PKTLSB)

/**
 * \brief macro for backends, not to be used by rig_set_mode et al.
 */
#define RIG_MODE_ECSS   (RIG_MODE_ECSSUSB|RIG_MODE_ECSSLSB)

//! @cond Doxygen_Suppress
#define RIG_DBLST_END 0     /* end marker in a preamp/att level list */
#define RIG_IS_DBLST_END(d) ((d)==0)
//! @endcond


/**
 * \brief Frequency range
 *
 * Put together a group of this struct in an array to define
 * what frequencies your rig has access to.
 */
typedef struct freq_range_list {
    freq_t startf;      /*!< Start frequency */
    freq_t endf;        /*!< End frequency */
    rmode_t modes;      /*!< Bit field of RIG_MODE's */
    int low_power;      /*!< Lower RF power in mW, -1 for no power (ie. rx list) */
    int high_power;     /*!< Higher RF power in mW, -1 for no power (ie. rx list) */
    vfo_t vfo;          /*!< VFO list equipped with this range */
    ant_t ant;          /*!< Antenna list equipped with this range, 0 means all, RIG_ANT_CURR means dedicated to certain bands and automatically switches, no set_ant command */
    char *label;        /*!< Label for this range that explains why.  e.g. Icom rigs USA, EUR, ITR, TPE, KOR */
} freq_range_t;

//! @cond Doxygen_Suppress
#define RIG_FRNG_END        {Hz(0),Hz(0),RIG_MODE_NONE,0,0,RIG_VFO_NONE}
#define RIG_IS_FRNG_END(r)  ((r).startf == Hz(0) && (r).endf == Hz(0))
//! @endcond

/**
 * \brief Tuning step definition
 *
 * Lists the tuning steps available for each mode.
 *
 * If a ts field in the list has RIG_TS_ANY value, this means the rig allows
 * its tuning step to be set to any value ranging from the lowest to the
 * highest (if any) value in the list for that mode.  The tuning step must be
 * sorted in the ascending order, and the RIG_TS_ANY value, if present, must
 * be the last one in the list.
 *
 * Note also that the minimum frequency resolution of the rig is determined by
 * the lowest value in the Tuning step list.
 *
 * \sa rig_set_ts(), rig_get_resolution()
 */
struct tuning_step_list {
    rmode_t modes;      /*!< Bit field of RIG_MODE's */
    shortfreq_t ts;     /*!< Tuning step in Hz */
};

//! @cond Doxygen_Suppress
#define RIG_TS_ANY          0
#define RIG_TS_END          {RIG_MODE_NONE, 0}
#define RIG_IS_TS_END(t)    ((t).modes == RIG_MODE_NONE && (t).ts == 0)
//! @endcond


/**
 * \brief Filter definition
 *
 * Lists the filters available for each mode.
 *
 * If more than one filter is available for a given mode, the first entry in
 * the array will be the default filter to use for the normal passband of this
 * mode.  The first entry in the array below the default normal passband is
 * the default narrow passband and the first entry in the array above the
 * default normal passband is the default wide passband.  Note: if there's no
 * lower width or upper width, then narrow or respectively wide passband is
 * equal to the default normal passband.
 *
 * If a width field in the list has RIG_FLT_ANY value, this means the rig
 * allows its passband width to be set to any value ranging from the lowest to
 * the highest value (if any) in the list for that mode.  The RIG_FLT_ANY
 * value, if present, must be the last one in the list.
 *
 * The width field is the narrowest passband in a transmit/receive chain with
 * regard to different IF.
 *
 * \sa rig_set_mode(), rig_passband_normal(), rig_passband_narrow(), rig_passband_wide()
 */
struct filter_list {
    rmode_t modes;      /*!< Bit field of RIG_MODE's */
    pbwidth_t width;    /*!< Passband width in Hz */
};
//! @cond Doxygen_Suppress
#define RIG_FLT_ANY         0
#define RIG_FLT_END         {RIG_MODE_NONE, 0}
#define RIG_IS_FLT_END(f)   ((f).modes == RIG_MODE_NONE)
#define DEBUGMSGSAVE_SIZE 24000
//! @endcond


/**
 * \brief Empty channel_t.flags field
 */
#define RIG_CHFLAG_NONE     0
/**
 * \brief skip memory channel during scan (lock out), channel_t.flags
 */
#define RIG_CHFLAG_SKIP     (1<<0)
/**
 * \brief DATA port mode flag
 */
#define RIG_CHFLAG_DATA     (1<<1)
/**
 * \brief programmed skip (PSKIP) memory channel during scan (lock out), channel_t.flags
 */
#define RIG_CHFLAG_PSKIP    (1<<2)

/**
 * \brief Extension attribute definition
 *
 */
struct ext_list {
    hamlib_token_t token;      /*!< Token ID */
    value_t val;        /*!< Value */
};

//! @cond Doxygen_Suppress
#define RIG_EXT_END     {0, {.i=0}}
#define RIG_IS_EXT_END(x)   ((x).token == 0)
//! @endcond

/**
 * \brief Channel structure
 *
 * The channel struct stores all the attributes peculiar to a VFO.
 *
 * \sa rig_set_channel(), rig_get_channel()
 */
struct channel {
    int channel_num;                    /*!< Channel number */
    int bank_num;                       /*!< Bank number */
    vfo_t vfo;                          /*!< VFO */
    ant_t ant;                            /*!< Selected antenna */
    freq_t freq;                        /*!< Receive frequency */
    rmode_t mode;                       /*!< Receive mode */
    pbwidth_t width;                    /*!< Receive passband width associated with mode */

    freq_t tx_freq;                     /*!< Transmit frequency */
    rmode_t tx_mode;                    /*!< Transmit mode */
    pbwidth_t tx_width;                 /*!< Transmit passband width associated with mode */

    split_t split;                      /*!< Split mode */
    vfo_t tx_vfo;                       /*!< Split transmit VFO */

    rptr_shift_t rptr_shift;            /*!< Repeater shift */
    shortfreq_t rptr_offs;              /*!< Repeater offset */
    shortfreq_t tuning_step;            /*!< Tuning step */
    shortfreq_t rit;                    /*!< RIT */
    shortfreq_t xit;                    /*!< XIT */
    setting_t funcs;                    /*!< Function status */
    value_t levels[RIG_SETTING_MAX];    /*!< Level values */
    tone_t ctcss_tone;                  /*!< CTCSS tone */
    tone_t ctcss_sql;                   /*!< CTCSS squelch tone */
    tone_t dcs_code;                    /*!< DCS code */
    tone_t dcs_sql;                     /*!< DCS squelch code */
    int scan_group;                     /*!< Scan group */
    unsigned int flags;                 /*!< Channel flags, see RIG_CHFLAG's */
    char channel_desc[HAMLIB_MAXCHANDESC];     /*!< Name */
    struct ext_list
            *ext_levels;                /*!< Extension level value list, NULL ended. ext_levels can be NULL */
    char tag[32];               /*!< TAG ASCII for channel name, etc */      
};

/**
 * \brief Channel structure typedef
 */
typedef struct channel channel_t;

/**
 * \brief Channel capability definition
 *
 * Definition of the attributes that can be stored/retrieved in/from memory
 */
struct channel_cap {
    unsigned bank_num:      1;  /*!< Bank number */
    unsigned vfo:           1;  /*!< VFO */
    unsigned ant:           1;  /*!< Selected antenna */
    unsigned freq:          1;  /*!< Receive frequency */
    unsigned mode:          1;  /*!< Receive mode */
    unsigned width:         1;  /*!< Receive passband width associated with mode */

    unsigned tx_freq:       1;  /*!< Transmit frequency */
    unsigned tx_mode:       1;  /*!< Transmit mode */
    unsigned tx_width:      1;  /*!< Transmit passband width associated with mode */

    unsigned split:         1;  /*!< Split mode */
    unsigned tx_vfo:        1;  /*!< Split transmit VFO */
    unsigned rptr_shift:    1;  /*!< Repeater shift */
    unsigned rptr_offs:     1;  /*!< Repeater offset */
    unsigned tuning_step:   1;  /*!< Tuning step */
    unsigned rit:           1;  /*!< RIT */
    unsigned xit:           1;  /*!< XIT */
    setting_t funcs;            /*!< Function status */
    setting_t levels;           /*!< Level values */
    unsigned ctcss_tone:    1;  /*!< CTCSS tone */
    unsigned ctcss_sql:     1;  /*!< CTCSS squelch tone */
    unsigned dcs_code:      1;  /*!< DCS code */
    unsigned dcs_sql:       1;  /*!< DCS squelch code */
    unsigned scan_group:    1;  /*!< Scan group */
    unsigned flags:         1;  /*!< Channel flags */
    unsigned channel_desc:  1;  /*!< Name */
    unsigned ext_levels:    1;  /*!< Extension level value list */
    unsigned tag:           1;  /*!< Has tag field e.g. FT991 */
};

/**
 * \brief Channel cap
 */
typedef struct channel_cap channel_cap_t;


/**
 * \brief Memory channel type definition
 *
 * Definition of memory types. Depending on the type, the content
 * of the memory channel has to be interpreted accordingly.
 * For instance, a RIG_MTYPE_EDGE channel_t will hold only a start
 * or stop frequency.
 *
 * \sa chan_list()
 */
typedef enum {
    RIG_MTYPE_NONE =    0,  /*!< None */
    RIG_MTYPE_MEM,          /*!< Regular */
    RIG_MTYPE_EDGE,         /*!< Scan edge */
    RIG_MTYPE_CALL,         /*!< Call channel */
    RIG_MTYPE_MEMOPAD,      /*!< Memory pad */
    RIG_MTYPE_SAT,          /*!< Satellite */
    RIG_MTYPE_BAND,         /*!< VFO/Band channel */
    RIG_MTYPE_PRIO,         /*!< Priority channel */
	RIG_MTYPE_VOICE,		/*!< Stored Voice Message */
	RIG_MTYPE_MORSE,		/*!< Morse Message */
	RIG_MTYPE_SPLIT			/*!< Split operations */
} chan_type_t;


/**
 * \brief Memory channel list definition
 *
 * Example for the Ic706MkIIG (99 memory channels, 2 scan edges, 2 call chans):
\code
    chan_t chan_list[] = {
        { 1, 99, RIG_MTYPE_MEM  },
        { 100, 103, RIG_MTYPE_EDGE },
        { 104, 105, RIG_MTYPE_CALL },
        RIG_CHAN_END
    }
\endcode
 */
struct chan_list {
    int startc;              /*!< Starting memory channel \b number */
    int endc;                /*!< Ending memory channel \b number */
    chan_type_t type;        /*!< Memory type. See #chan_type_t */
    channel_cap_t mem_caps;  /*!< Definition of attributes that can be stored/retrieved */
};

//! @cond Doxygen_Suppress
#define RIG_CHAN_END        {0,0,RIG_MTYPE_NONE}
#define RIG_IS_CHAN_END(c)  ((c).type == RIG_MTYPE_NONE)
//! @endcond

/**
 * \brief Special memory channel value to tell rig_lookup_mem_caps() to retrieve all the ranges
 */
#define RIG_MEM_CAPS_ALL    -1

/**
 * \brief chan_t type
 */
typedef struct chan_list chan_t;


/**
 * \brief level/parm granularity definition
 *
 * The granularity is undefined if min = 0, max = 0, and step = 0.
 *
 * For float settings, if min.f = 0 and max.f = 0 (and step.f != 0), max.f is
 * assumed to be actually equal to 1.0.
 *
 * If step = 0 (and min and/or max are not null), then this means step can
 * have maximum resolution, depending on type (int or float).
 */
struct gran {
    value_t min;        /*!< Minimum value */
    value_t max;        /*!< Maximum value */
    value_t step;       /*!< Step */
};

/**
 * \brief gran_t type
 */
typedef struct gran gran_t;

/* Comma-join helpers for constructing gran_t.step.s enum/string values */
#define GRAN_VALUES1(a) a
#define GRAN_VALUES2(a,b) a "," b
#define GRAN_VALUES3(a,b,c) a "," b "," c
#define GRAN_VALUES4(a,b,c,d) a "," b "," c "," d
#define GRAN_VALUES5(a,b,c,d,e) a "," b "," c "," d "," e
#define GRAN_VALUES6(a,b,c,d,e,f) a "," b "," c "," d "," e "," f
#define GRAN_VALUES7(a,b,c,d,e,f,g) a "," b "," c "," d "," e "," f "," g
#define GRAN_VALUES8(a,b,c,d,e,f,g,h) a "," b "," c "," d "," e "," f "," g "," h


/**
 * \brief Calibration table struct
 */
struct cal_table {
    int size;                   /*!< number of plots in the table */
    struct {
        int raw;                /*!< raw (A/D) value, as returned by \a RIG_LEVEL_RAWSTR */
        int val;                /*!< associated value, basically the measured dB value */
    } table[HAMLIB_MAX_CAL_LENGTH];    /*!< table of plots */
};

/**
 * \brief calibration table type
 *
 * cal_table_t is a data type suited to hold linear calibration.
 * cal_table_t.size tells the number of plots cal_table_t.table contains.
 *
 * If a value is below or equal to cal_table_t.table[0].raw,
 * rig_raw2val() will return cal_table_t.table[0].val.
 *
 * If a value is greater or equal to cal_table_t.table[cal_table_t.size-1].raw,
 * rig_raw2val() will return cal_table_t.table[cal_table_t.size-1].val.
 */
typedef struct cal_table cal_table_t;

//! @cond Doxygen_Suppress
#define EMPTY_STR_CAL { 0, { { 0, 0 }, } }
//! @endcond Doxygen_Suppress


/**
 * \brief Calibration table struct for float values
 */
struct cal_table_float {
  int size;                   /*!< number of plots in the table */
  struct {
    int raw;                  /*!< raw (A/D) value */
    float val;                /*!< associated value */
  } table[HAMLIB_MAX_CAL_LENGTH];    /*!< table of plots */
};

/**
 * \brief calibration table type for float values
 *
 * cal_table_float_t is a data type suited to hold linear calibration.
 * cal_table_float_t.size tells the number of plots cal_table_float_t.table contains.
 *
 * If a value is below or equal to cal_table_float_t.table[0].raw,
 * rig_raw2val_float() will return cal_table_float_t.table[0].val.
 *
 * If a value is greater or equal to cal_table_float_t.table[cal_table_float_t.size-1].raw,
 * rig_raw2val_float() will return cal_table_float_t.table[cal_table_float_t.size-1].val.
 */
typedef struct cal_table_float cal_table_float_t;

//! @cond Doxygen_Suppress
#define EMPTY_FLOAT_CAL { 0, { { 0, 0f }, } }

typedef int (* chan_cb_t)(RIG *, vfo_t vfo, channel_t **, int, const chan_t *, rig_ptr_t);
typedef int (* confval_cb_t)(RIG *,
                             const struct confparams *,
                             value_t *,
                             rig_ptr_t);
//! @endcond

/**
 * \brief Spectrum scope
 */
struct rig_spectrum_scope
{
    int id;
    char *name;
};

/**
 * \brief Spectrum scope modes
 */
enum rig_spectrum_mode_e {
    RIG_SPECTRUM_MODE_NONE = 0,
    RIG_SPECTRUM_MODE_CENTER,            /*!< Spectrum scope centered around the VFO frequency */
    RIG_SPECTRUM_MODE_FIXED,             /*!< Spectrum scope edge frequencies are fixed */
    RIG_SPECTRUM_MODE_CENTER_SCROLL,     /*!< Spectrum scope edge frequencies are fixed, but identical to what the center mode would use. Scrolling is enabled. */
    RIG_SPECTRUM_MODE_FIXED_SCROLL,      /*!< Spectrum scope edge frequencies are fixed with scrolling enabled */
};

/**
 * \brief Spectrum scope averaging modes
 */
struct rig_spectrum_avg_mode
{
    int id;
    char *name;
};

/**
 * \brief Represents a single line of rig spectrum scope FFT data.
 *
 * The data levels specify the range of the spectrum scope FFT data.
 * The minimum level should represent the lowest numeric value and the lowest signal level in dB.
 * The maximum level should represent the highest numeric value and the highest signal level in dB.
 * The data level values are assumed to represent the dB strength scale in a linear way.
 *
 * Note that the data level and signal strength ranges may change depending on the settings of the rig.
 * At least on Kenwood the sub-scope provides different kind of data compared to the main scope.
 */
struct rig_spectrum_line
{
    int id; /*!< Numeric ID of the spectrum scope data stream identifying the VFO/receiver. First ID is zero. Rigs with multiple scopes usually have identifiers, such as 0 = Main, 1 = Sub. */

    int data_level_min; /*!< The numeric value that represents the minimum signal level. */
    int data_level_max; /*!< The numeric value that represents the maximum signal level. */
    double signal_strength_min; /*!< The strength of the minimum signal level in dB. */
    double signal_strength_max; /*!< The strength of the maximum signal level in dB. */

    enum rig_spectrum_mode_e spectrum_mode; /*!< Spectrum mode. */

    freq_t center_freq; /*!< Center frequency of the spectrum scope in Hz in RIG_SPECTRUM_CENTER mode. */
    freq_t span_freq;   /*!< Span of the spectrum scope in Hz in RIG_SPECTRUM_CENTER mode. */

    freq_t low_edge_freq;  /*!< Low edge frequency of the spectrum scope in Hz in RIG_SPECTRUM_FIXED mode. */
    freq_t high_edge_freq; /*!< High edge frequency of the spectrum scope in Hz in RIG_SPECTRUM_FIXED mode. */

    size_t spectrum_data_length;     /*!< Number of bytes of 8-bit spectrum data in the data buffer. The amount of data may vary if the rig has multiple spectrum scopes, depending on the scope. */
    unsigned char *spectrum_data; /*!< 8-bit spectrum data covering bandwidth of either the span_freq in center mode or from low edge to high edge in fixed mode. A higher value represents higher signal strength. */
};

/*
 * Audio and I/Q streaming types
 */

/* Sample format flags — can be OR'd for capability bitmask.
 * Sample payload is little-endian on the wire. */
#define RIG_STREAM_FORMAT_PCM_S8      (1<<0)
#define RIG_STREAM_FORMAT_PCM_U8      (1<<1)
#define RIG_STREAM_FORMAT_PCM_S16     (1<<2)
#define RIG_STREAM_FORMAT_PCM_F32     (1<<3)
#define RIG_STREAM_FORMAT_OPUS        (1<<4)
/* Bits 5-15 free for future audio formats */
#define RIG_STREAM_FORMAT_IQ_CS8      (1<<16)
#define RIG_STREAM_FORMAT_IQ_CU8      (1<<17)
#define RIG_STREAM_FORMAT_IQ_CS16     (1<<18)
#define RIG_STREAM_FORMAT_IQ_CF32     (1<<19)

typedef uint32_t rig_stream_format_t;

typedef enum {
    RIG_STREAM_TYPE_AUDIO_RX = 0,
    RIG_STREAM_TYPE_AUDIO_TX,
    RIG_STREAM_TYPE_IQ_RX,
    RIG_STREAM_TYPE_IQ_TX,
    RIG_STREAM_TYPE_COUNT           /* sentinel — not a valid type */
} rig_stream_type_t;

/* Sized so the frontend-derived effective rate list (union of native,
 * curated standard, and integer-divisible rates) does not trim in
 * realistic cases. */
#define HAMLIB_MAX_STREAM_RATES 32
#define HAMLIB_MAX_STREAM_CAPS  8
#define HAMLIB_MAX_STREAMS      32
/* Entries in a caps channel-count list (0-terminated, like the rate
 * lists). Bounds the ALLOWED-COUNT list, not the counts themselves. */
#define HAMLIB_MAX_STREAM_CHANNEL_COUNTS 16

/* Stream capability flags */
#define RIG_STREAM_CAP_TIMED_TX_COARSE  (1ULL<<0)  /* start-at-T play-out gating */
#define RIG_STREAM_CAP_TIMED_TX_SAMPLE  (1ULL<<1)  /* sample-accurate hw scheduling */
#define RIG_STREAM_CAP_BURST_PTT        (1ULL<<2)  /* SOB/EOB auto-keys PTT */
#define RIG_STREAM_CAP_HW_TIME          (1ULL<<3)  /* hardware time source available */
/* caps_flags is a single 64-bit namespace: future flags extend it with
 * (1ULL<<n) — the wire carries flag NAMES, so no key ever changes. */

/* Conversion stages between the hardware and an open stream: the stages
 * rig_stream_get_conversions() reports as running, and the stages
 * rig_stream_config.require_native demands NOT run. RIG_STREAM_CONV_NONE
 * means a native stream — the bytes pass untouched between the hardware and
 * the application, and as a require_native value it demands nothing.
 * Anything else names exactly which stages are meant. */
#define RIG_STREAM_CONV_NONE      0       /* native stream / no demand */
#define RIG_STREAM_CONV_FORMAT   (1<<0)   /* sample format converted */
#define RIG_STREAM_CONV_RATE     (1<<1)   /* resampled */
#define RIG_STREAM_CONV_CHANNELS (1<<2)   /* channel count mapped */
/* Every stage, present and future — the value rig_stream_config.require_native
 * takes to demand a fully native stream. Deliberately every bit rather than the
 * OR of the three above: a stage added by a later release is then forbidden
 * too, without the caller recompiling. Never test a REPORTED bitmask against
 * it; test the individual stage bits. */
#define RIG_STREAM_CONV_ALL       0xffffffffU

/* Streaming capability descriptor. Two views share this struct:
 *
 * - BACKENDS author it with the classic fields (formats, sample_rates,
 *   channels) describing the HARDWARE-NATIVE truth, and leave the
 *   native_* fields zero.
 * - APPLICATIONS read it through rig_stream_caps_at(), which (after
 *   rig_open) serves a frontend-derived copy in which the classic fields
 *   have been widened to the EFFECTIVE set — everything rig_stream_open
 *   accepts, conversions included — and native_* carries what the backend
 *   declared. A request outside the native set but inside the effective set
 *   is served through frontend conversion (see RIG_STREAM_CONV_*). */
struct rig_stream_caps {
    rig_stream_type_t type;
    rig_stream_format_t formats;            /* Openable formats (effective set
                                             * in the derived app view; backends
                                             * declare native here) */
    int32_t sample_rates[HAMLIB_MAX_STREAM_RATES]; /* Openable rates, 0-terminated
                                             * (effective in the app view) */
    int32_t channels[HAMLIB_MAX_STREAM_CHANNEL_COUNTS]; /* Openable channel
                                             * counts, 0-terminated ascending
                                             * list (effective in the app
                                             * view; backends declare the
                                             * hardware-native counts, which
                                             * need not be contiguous). The
                                             * list is exact: every openable
                                             * count is listed, none implied */
    int32_t max_streams;                    /* Concurrent streams of this type */
    int32_t tx_schedule_horizon_ms;         /* Max lead time for a timed TX
                                             * burst (0 = not schedulable) */
    uint64_t caps_flags;                    /* RIG_STREAM_CAP_* (8-aligned
                                             * offset by construction) */

    /* Hardware-native view, filled by the frontend in the derived caps
     * served by rig_stream_caps_at(). Backends leave these zero — except
     * a relaying backend serving pre-derived caps (see the stream_caps
     * pointer in struct rig_caps). */
    rig_stream_format_t native_formats;
    int32_t native_sample_rates[HAMLIB_MAX_STREAM_RATES]; /* 0-terminated */
    int32_t native_channels[HAMLIB_MAX_STREAM_CHANNEL_COUNTS]; /* 0-terminated */

    uint32_t _reserved32[1];                /* ABI headroom, tail-only. Policy:
                                             * 32-bit scalars carve from here
                                             * (this slot also keeps the u64
                                             * reserve 8-aligned with no hidden
                                             * padding)... */
    uint64_t _reserved[4];                  /* ...64-bit scalars carve from the
                                             * front of this array. NEVER append
                                             * fields after it: rig_caps.
                                             * stream_caps is a publicly
                                             * indexable array, so sizeof is
                                             * frozen for the ABI major. */
};

struct rig_stream_config {
    size_t struct_size;                     /* Allocator stamps sizeof. A shorter
                                             * prefix must include channels and
                                             * end between fields. */
    rig_stream_type_t type;
    rig_stream_format_t format;             /* Single RIG_STREAM_FORMAT_* value */
    int32_t sample_rate;
    int32_t channels;
    int32_t frame_samples;                  /* Samples per frame (0 = backend default) */
    size_t buffer_bytes;                    /* Ring buffer capacity in bytes (0 = default) */
    uint32_t buffer_duration_ms;            /* If non-zero and buffer_bytes==0, derive size */
    uint32_t time_stale_coarse_ms;          /* Staleness: downgrade accuracy to
                                             * COARSE (0 = rig/built-in default) */
    uint32_t time_stale_invalidate_ms;      /* Staleness: clear time_valid
                                             * (0 = rig/built-in default) */
    uint32_t mtu;                           /* Sender path MTU in bytes for
                                             * datagram packetization (0 =
                                             * default 1500). Clamped to a
                                             * jumbo-frame ceiling; query the
                                             * effective, frame-aligned payload
                                             * with rig_stream_get_max_payload(). */
    uint32_t transport_buffer_ms;           /* Transport buffer as ms of stream
                                             * data (0 = rig token / built-in
                                             * 250 ms). Overridden by transport_buffer_bytes. */
    uint32_t transport_buffer_bytes;        /* Explicit transport buffer bytes
                                             * (0 = derive from transport_buffer_ms/rate) */
    uint32_t require_native;                /* Stages that MUST be served
                                             * natively, as a bitmask of
                                             * RIG_STREAM_CONV_*: the open fails
                                             * with -RIG_ENAVAIL rather than
                                             * install any stage listed here.
                                             * RIG_STREAM_CONV_NONE (0, the
                                             * default) = convert whatever the
                                             * request needs; RIG_STREAM_CONV_ALL
                                             * = a fully native stream. Stages
                                             * left out are still converted as
                                             * needed, so RIG_STREAM_CONV_RATE
                                             * alone demands a native sample rate
                                             * while allowing format and channel
                                             * conversion. */
#if SIZE_MAX > UINT32_MAX
    uint32_t _reserved;                     /* Former tail padding. Never reuse. */
#endif
};

typedef struct rig_stream rig_stream_t;     /* Opaque — defined in src/stream.h */

/* Metadata field presence flags. Bit order follows the struct field order
 * (and wire offsets): vfo_id, ptt, center_freq, vfo_freq. */
#define RIG_STREAM_META_VFO_ID       (1<<0)  /* vfo_id is valid */
#define RIG_STREAM_META_PTT       (1<<1)  /* ptt is valid */
#define RIG_STREAM_META_CENTER_FREQ (1<<2)  /* center_freq is valid (I/Q streams) */
#define RIG_STREAM_META_VFO_FREQ  (1<<3)  /* vfo_freq is valid (optional) */
/* Bits (1<<4) and above are reserved; the metadata block grows append-only at
 * fixed offsets. Earmarks: (1<<4) = SPECTRAL_INVERSION, plus a future RF_OFFSET
 * (transverter antenna-plane freq).
 * Do not reuse a reserved bit for something else. */

struct rig_stream_metadata {
    uint32_t field_mask;        /* Which fields are valid (RIG_STREAM_META_*) */
    uint64_t sample_index;      /* Sample index this metadata applies to (matches
                                   the 64-bit packet-header timestamp) */
    uint8_t  vfo_id;            /* VFO identifier */
    uint8_t  ptt;               /* PTT state (0=RX, 1=TX) */
    freq_t   center_freq;       /* RF center of the I/Q window in Hz; the
                                   frequency that maps to DC/baseband. Mandatory
                                   for I/Q streams (equals vfo_freq for radios
                                   whose window tracks the dial). Unused for
                                   audio. */
    freq_t   vfo_freq;          /* Primary demod (dial) frequency in Hz.
                                   Optional: for a multi-slice I/Q window it is
                                   the primary slice or absent. */
    uint64_t _reserved[4];      /* ABI headroom; new fields carve 8-byte slots
                                   from the front. Library fillers zero it;
                                   callers SHOULD zero-init the struct. */
};

/*
 * Stream time model: capture-time anchors and timed transmit
 */

/* Provenance of an absolute-time value */
enum rig_stream_time_source {
    RIG_STREAM_TIME_SRC_NONE = 0,   /* no time reference */
    RIG_STREAM_TIME_SRC_HOST,       /* host CLOCK_REALTIME */
    RIG_STREAM_TIME_SRC_GPS,        /* GPS-disciplined */
    RIG_STREAM_TIME_SRC_NTP,        /* NTP-disciplined host clock */
    RIG_STREAM_TIME_SRC_PTP,        /* IEEE 1588 */
    RIG_STREAM_TIME_SRC_RADIO       /* radio-reported, untraceable epoch */
};

/* Coarse absolute-time accuracy hint (orthogonal to SAMPLE_REFERENCED) */
enum rig_stream_time_accuracy {
    RIG_STREAM_TIME_ACC_UNKNOWN = 0,
    RIG_STREAM_TIME_ACC_COARSE,         /* > 1 ms */
    RIG_STREAM_TIME_ACC_MS,             /* ~1 ms (NTP-synced host) */
    RIG_STREAM_TIME_ACC_US,             /* ~1 us */
    RIG_STREAM_TIME_ACC_100NS           /* <= 100 ns (GPS/PPS) */
};

/* Time flags — RX uses LOCKED/HOLDOVER/DISCONTINUITY/SAMPLE_REFERENCED,
 * TX uses SOB/EOB. Bit 6 reserved for a leap-second straddle marker. */
#define RIG_STREAM_TIME_FLAG_LOCKED            (1<<0)
#define RIG_STREAM_TIME_FLAG_HOLDOVER          (1<<1)  /* lost lock, coasting */
#define RIG_STREAM_TIME_FLAG_DISCONTINUITY     (1<<2)  /* gap/overrun precedes */
#define RIG_STREAM_TIME_FLAG_SOB               (1<<3)  /* TX: start of burst */
#define RIG_STREAM_TIME_FLAG_EOB               (1<<4)  /* TX: end of burst */
#define RIG_STREAM_TIME_FLAG_TX_TIMED          (1<<0)  /* TX: seconds/picoseconds
                                                     hold a scheduled UTC
                                                     instant (shares the bit
                                                     with RX-only LOCKED) */
#define RIG_STREAM_TIME_FLAG_SAMPLE_REFERENCED (1<<5)  /* tied to the radio
                                                     sample clock */
#define RIG_STREAM_TIME_FLAG_DISC_OVERRUN      (1<<7)  /* with DISCONTINUITY: cause
                                                     was a consumer-side ring
                                                     overrun, not radio loss */

/* Cause attribution for rig_stream_read_info.drop_flags */
#define RIG_STREAM_DROP_GAP      (1<<0)  /* radio/network-side marked gap */
#define RIG_STREAM_DROP_OVERRUN  (1<<1)  /* ring overrun (consumer slow) */
#define RIG_STREAM_DROP_UNSIZED  (1<<2)  /* an unknown-size gap also precedes;
                                            dropped_samples is a lower bound */
#define RIG_STREAM_DROP_LINK     (1<<3)  /* network client: app-link UDP loss */
#define RIG_STREAM_DROP_CONCEALED (1<<4) /* with GAP or OVERRUN: the lost samples
                                            were replaced with silence, so they
                                            are NOT in dropped_samples and the
                                            sample index has no hole */

/* Correlates a producer sample index with UTC wall-clock time */
struct rig_stream_time_anchor {
    uint64_t sample_index;      /* ring-buffer producer domain */
    int64_t  seconds;           /* UTC, Unix epoch */
    uint64_t picoseconds;       /* 0..999,999,999,999 */
    uint8_t  source;            /* enum rig_stream_time_source */
    uint8_t  flags;             /* RIG_STREAM_TIME_FLAG_* */
    uint8_t  accuracy;          /* enum rig_stream_time_accuracy */
    uint64_t _reserved[4];      /* ABI headroom; fillers zero it (see above) */
};

/* Per-read result info (RX); filled by rig_stream_read when non-NULL */
struct rig_stream_read_info {
    uint64_t sample_index;      /* producer index of first returned sample */
    uint32_t dropped_samples;   /* known-size hole before this read, any
                                   cause (marked gap and/or overrun) */
    uint8_t  drop_flags;        /* RIG_STREAM_DROP_* cause attribution */
    int32_t  time_valid;        /* 1 if the time fields are meaningful */
    int64_t  seconds;           /* UTC, Unix epoch */
    uint64_t picoseconds;       /* 0..999,999,999,999 */
    uint8_t  time_source;       /* enum rig_stream_time_source */
    uint8_t  time_flags;        /* RIG_STREAM_TIME_FLAG_* */
    uint8_t  time_accuracy;     /* enum rig_stream_time_accuracy */
    uint32_t codec_frame_samples; /* Codec streams: decoded duration of the
                                   * returned codec frame in samples (0 =
                                   * unknown). Raw streams: 0. (Occupies
                                   * former tail padding; the reserved
                                   * array below is untouched.) */
    uint64_t _reserved[4];      /* ABI headroom; rig_stream_read zeroes it.
                                   Policy: scalar additions fill padding
                                   holes first, then carve whole slots from
                                   the FRONT of this array — keep it one
                                   array. */
};

/* Per-write burst target (TX); passed to rig_stream_write when non-NULL.
 * No source/accuracy: the target is a request, not a measurement. */
struct rig_stream_write_info {
    int32_t  time_valid;        /* 0 = send immediately (no scheduling) */
    int64_t  seconds;           /* UTC target */
    uint64_t picoseconds;       /* 0..999,999,999,999 */
    uint8_t  flags;             /* SOB/EOB only. Set time_valid to schedule. */
    uint32_t codec_frame_samples; /* Codec streams: decoded duration of the
                                   * written codec frame in samples, declared
                                   * by the application (0 allowed = unknown;
                                   * timing features then degrade). Ignored
                                   * for raw streams. (Occupies former tail
                                   * padding; the reserved array below is
                                   * untouched.) */
    uint64_t _reserved[2];      /* ABI headroom; caller SHOULD zero-init.
                                   Same carve policy as
                                   rig_stream_read_info. */
};

/* Stream health snapshot returned by rig_stream_get_stats() */
struct rig_stream_stats {
    /* event counts (local) */
    uint32_t overruns;          /* RX ring loss or backend drops, including
                                   TX packets the daemon could not admit */
    uint32_t underruns;         /* local blocking read timed out empty */
    uint32_t gaps;              /* radio/network-side gaps marked by backend */
    uint32_t gaps_unknown;      /* subset of gaps with unknown size */
    uint32_t link_loss;         /* network client only: app-link UDP loss */
    uint32_t tx_late;           /* timed TX bursts that missed their slot */
    /* remote (server-reported) event counts, network client only */
    uint32_t remote_overruns;   /* TX ring overruns / RX overrun-replay upstream */
    uint32_t remote_underruns;  /* TX ring underruns reported by the server */
    uint32_t write_events_dropped; /* write-status events dropped on FIFO overflow */
    uint32_t fail_reason;       /* RIG_COMM_REASON_* the stream's source died
                                   with (reads/writes return -RIG_EIO);
                                   RIG_COMM_REASON_NONE while healthy.
                                   (Occupies former padding.) */
    /* lost-sample totals (per cause) */
    uint64_t dropped_samples_gap;     /* lower bound if gaps_unknown > 0 */
    uint64_t dropped_samples_overrun;
    uint64_t dropped_samples_link;    /* network client only */
    uint64_t codec_frames;         /* Codec streams: whole codec frames
                                      produced through the ring (equals
                                      the datagram count today — one frame
                                      per datagram — but counts frames,
                                      surviving any future packing).
                                      0 on raw streams. */
    /* concealed-sample totals: losses replaced with silence
       (RIG_STREAM_DROP_CONCEALED), not part of dropped_samples_* */
    uint64_t concealed_samples_gap;
    uint64_t concealed_samples_overrun;
    uint64_t _reserved[3];         /* ABI headroom; rig_stream_get_stats
                                      zeroes it (see rig_stream_metadata) */
};

/* Write-status event kind (TX streams). Delivered by
 * rig_stream_wait_write_status(); RX issues arrive inline via
 * rig_stream_read_info instead. */
enum rig_stream_write_event {
    RIG_STREAM_WRITE_EVENT_NONE     = 0,
    RIG_STREAM_WRITE_EVENT_LATE     = 1,  /* timed-TX burst missed its slot */
    RIG_STREAM_WRITE_EVENT_UNDERRUN = 2,  /* TX ring emptied (writer too slow) */
    RIG_STREAM_WRITE_EVENT_OVERRUN  = 3   /* TX data dropped downstream */
};

/* rig_stream_write_status.flags bits */
#define RIG_STREAM_WRITE_STATUS_TIME_VALID (1<<0) /* seconds/picoseconds valid */
#define RIG_STREAM_WRITE_STATUS_REMOTE     (1<<1) /* occurred on the remote radio */

/* Async write-status event, returned by rig_stream_wait_write_status().
 * Mirrors rig_stream_read_info (what / where / when). The event channel is
 * TX-stream only. seconds/picoseconds are meaningful only when the TIME_VALID
 * flag is set; dropped_samples/lateness are 0 when not applicable. */
struct rig_stream_write_status {
    uint16_t event;             /* enum rig_stream_write_event */
    uint16_t flags;             /* RIG_STREAM_WRITE_STATUS_* */
    uint64_t sample_index;      /* producer index the event refers to */
    uint32_t dropped_samples;   /* samples lost on UNDERRUN/OVERRUN; 0 if N/A */
    int64_t  lateness;          /* samples a timed burst was late (LATE); 0 if N/A */
    int32_t  time_valid;        /* 1 if seconds/picoseconds are meaningful */
    int64_t  seconds;           /* UTC, Unix epoch */
    uint64_t picoseconds;       /* 0..999,999,999,999 */
    uint8_t  time_source;       /* enum rig_stream_time_source */
    uint8_t  time_flags;        /* RIG_STREAM_TIME_FLAG_* */
    uint8_t  time_accuracy;     /* enum rig_stream_time_accuracy */
    uint64_t _reserved[4];      /* ABI headroom; filler zeroes it */
};


/**
 * \brief What kind of fix a position comes from
 */
enum rig_position_fix {
    RIG_POSITION_FIX_NONE = 0,   /*!< a source, but no fix */
    RIG_POSITION_FIX_2D,         /*!< latitude and longitude */
    RIG_POSITION_FIX_3D,         /*!< latitude, longitude and altitude */
    RIG_POSITION_FIX_UNKNOWN     /*!< a position, the source does not say which kind */
};

/**
 * \brief Where a position comes from
 */
enum rig_position_origin {
    RIG_POSITION_ORIGIN_UNKNOWN = 0, /*!< not known */
    RIG_POSITION_ORIGIN_RIG,       /*!< the radio's own receiver, asked over CAT */
    RIG_POSITION_ORIGIN_EXTERNAL,  /*!< a GPS feed beside the radio */
    RIG_POSITION_ORIGIN_MANUAL     /*!< typed into the radio */
};

/* rig_position.valid bits */
#define RIG_POSITION_VALID_LATLON      (1<<0)  /*!< latitude and longitude */
#define RIG_POSITION_VALID_ALTITUDE    (1<<1)  /*!< altitude */
#define RIG_POSITION_VALID_SPEED       (1<<2)  /*!< speed */
#define RIG_POSITION_VALID_COURSE      (1<<3)  /*!< course */
#define RIG_POSITION_VALID_FIX_TIME    (1<<4)  /*!< fix_seconds and fix_millis */
#define RIG_POSITION_VALID_SATELLITES  (1<<5)  /*!< satellites */
#define RIG_POSITION_VALID_HDOP        (1<<6)  /*!< hdop */
#define RIG_POSITION_VALID_TIME_IS_GPS (1<<7)  /*!< the source says it has a fix, so fix time is GPS time */

/* rig_position.flags bits */
#define RIG_POSITION_FLAG_STALE        (1<<0)  /*!< older than the gps_stale_ms option */

/**
 * \brief A position, returned by rig_get_position()
 *
 * A field means something only when its bit in \c valid is set. \c fix
 * always does. \c origin, \c flags and \c age_ms do once something has been
 * received from the source; until then \c fix is RIG_POSITION_FIX_NONE and
 * they carry no meaning.
 */
struct rig_position {
    uint32_t valid;             /*!< RIG_POSITION_VALID_* */
    uint8_t  fix;               /*!< enum rig_position_fix */
    uint8_t  origin;            /*!< enum rig_position_origin */
    uint8_t  flags;             /*!< RIG_POSITION_FLAG_* */
    double   latitude;          /*!< degrees, north positive */
    double   longitude;         /*!< degrees, east positive */
    double   altitude;          /*!< metres above mean sea level */
    double   speed;             /*!< metres per second */
    double   course;            /*!< degrees true */
    int32_t  satellites;        /*!< satellites used */
    float    hdop;              /*!< horizontal dilution of precision */
    int64_t  fix_seconds;       /*!< time of the fix: UTC, Unix epoch */
    uint32_t fix_millis;        /*!< and its milliseconds */
    uint32_t age_ms;            /*!< since Hamlib received it */
    uint64_t _reserved[4];      /*!< ABI headroom; filler zeroes it */
};

/* rig_time.valid bits */
#define RIG_TIME_VALID_HOST_OFFSET (1<<0)   /*!< host_offset_us */
#define RIG_TIME_VALID_AGE         (1<<1)   /*!< age_ms */

/**
 * \brief UTC now, returned by rig_get_time()
 *
 * \c source and \c flags say where the time comes from and whether the GPS is
 * locked. \c host_offset_us and \c age_ms mean something only when their bit
 * in \c valid is set; the other fields always do.
 */
struct rig_time {
    uint32_t valid;            /*!< RIG_TIME_VALID_* */
    uint8_t  source;           /*!< enum rig_stream_time_source */
    uint8_t  accuracy;         /*!< enum rig_stream_time_accuracy */
    uint8_t  flags;            /*!< RIG_STREAM_TIME_FLAG_LOCKED, RIG_STREAM_TIME_FLAG_HOLDOVER */
    int64_t  seconds;          /*!< UTC now, Unix epoch */
    uint64_t picoseconds;      /*!< 0..999,999,999,999 */
    uint32_t uncertainty_ms;   /*!< Hamlib's own estimate, not a bound; 0: not known */
    uint32_t age_ms;           /*!< since the last GPS time mark */
    int64_t  host_offset_us;   /*!< GPS time minus the clock of the computer that has the GPS */
    uint64_t _reserved[4];     /*!< ABI headroom; filler zeroes it */
};


/**
 * Config item for deferred processing
 *  (Funky names to avoid clash with perl keywords. Sheesh.)
 **/
struct deferred_config_item {
  struct deferred_config_item *nextt;
  hamlib_token_t token;
  char *value;                  // strdup'ed, must be freed
};
typedef struct deferred_config_item deferred_config_item_t;

struct deferred_config_header {
  struct deferred_config_item *firstt;   // NULL if none
  struct deferred_config_item *lastt;
};
typedef struct deferred_config_header deferred_config_header_t;


/**
 * Convenience macro to map the `rig_model` number and `macro_name` string from riglist.h.
 *
 * Used when populating a backend rig_caps structure.
 */
#define RIG_MODEL(arg) .rig_model=arg,.macro_name=#arg

#define HAMLIB_CHECK_RIG_CAPS "HAMLIB_CHECK_RIG_CAPS"

/**
 * \brief Rig data structure.
 *
 * Basic rig type, can store some useful info about different radios.  Each
 * backend must be able to populate this structure, so we can make useful
 * inquiries about capabilities.
 *
 * The main idea of this struct is that it will be defined by the backend rig
 * driver, and will remain readonly for the application.  Fields that need to
 * be modifiable by the application are copied into the struct rig_state,
 * which is a kind of private storage of the RIG instance.
 *
 * This way, you can have several rigs running within the same application,
 * sharing the struct rig_caps of the backend, while keeping their own
 * customized data.
 *
 * mdblack: Don't move or add fields around without bumping the version numbers
 *          DLL or shared library replacement depends on order
 */
struct rig_caps {
    rig_model_t rig_model;      /*!< Rig model. */
    const char *model_name;     /*!< Model name. */
    const char *mfg_name;       /*!< Manufacturer. */
    const char *version;        /*!< Driver version. */
    const char *copyright;      /*!< Copyright info. */
    enum rig_status_e status;   /*!< Driver status. */

    int rig_type;               /*!< Rig type. */
    ptt_type_t ptt_type;        /*!< Type of the PTT port. */
    dcd_type_t dcd_type;        /*!< Type of the DCD port. */
    rig_port_t port_type;       /*!< Type of communication port. */

    int serial_rate_min;        /*!< Minimum serial speed. */
    int serial_rate_max;        /*!< Maximum serial speed. */
    int serial_data_bits;       /*!< Number of data bits. */
    int serial_stop_bits;       /*!< Number of stop bits. */
    enum serial_parity_e serial_parity;         /*!< Parity. */
    enum serial_handshake_e serial_handshake;   /*!< Handshake. */

    int write_delay;            /*!< Delay between each byte sent out, in mS */
    int post_write_delay;       /*!< Delay between each commands send out, in mS */
    int timeout;                /*!< Timeout, in mS */
    int retry;                  /*!< Maximum number of retries if command fails, 0 to disable */

    setting_t has_get_func;     /*!< List of get functions */
    setting_t has_set_func;     /*!< List of set functions */
    setting_t has_get_level;    /*!< List of get level */
    setting_t has_set_level;    /*!< List of set level */
    setting_t has_get_parm;     /*!< List of get parm */
    setting_t has_set_parm;     /*!< List of set parm */

    gran_t level_gran[RIG_SETTING_MAX]; /*!< level granularity (i.e. steps) */
    gran_t parm_gran[RIG_SETTING_MAX];  /*!< parm granularity (i.e. steps) */

    const struct confparams *extparms;  /*!< Extension parm list, \sa ext.c */
    const struct confparams *extlevels; /*!< Extension level list, \sa ext.c */
    const struct confparams *extfuncs; /*!< Extension func list, \sa ext.c */
    int *ext_tokens;                    /*!< Extension token list */

    tone_t *ctcss_list;   /*!< CTCSS tones list, zero ended */
    tone_t *dcs_list;     /*!< DCS code list, zero ended */

    int preamp[HAMLIB_MAXDBLSTSIZ];    /*!< Preamp list in dB, 0 terminated */
    int attenuator[HAMLIB_MAXDBLSTSIZ];    /*!< Attenuator list in dB, 0 terminated */
    shortfreq_t max_rit;        /*!< max absolute RIT */
    shortfreq_t max_xit;        /*!< max absolute XIT */
    shortfreq_t max_ifshift;    /*!< max absolute IF-SHIFT */

    int agc_level_count; /*!< Number of supported AGC levels. Zero indicates all modes should be available (for backwards-compatibility). */
    enum agc_level_e agc_levels[HAMLIB_MAX_AGC_LEVELS]; /*!< Supported AGC levels */

    ann_t announces;            /*!< Announces bit field list */

    vfo_op_t vfo_ops;           /*!< VFO op bit field list */
    scan_t scan_ops;            /*!< Scan bit field list */
    int targetable_vfo;         /*!< Bit field list of direct VFO access commands */
    int transceive;             /*!< \deprecated Use async_data_supported instead */

    int bank_qty;               /*!< Number of banks */
    int chan_desc_sz;           /*!< Max length of memory channel name */

    chan_t chan_list[HAMLIB_CHANLSTSIZ];   /*!< Channel list, zero ended */

    // As of 2020-02-12 we know of 5 models from Icom USA, EUR, ITR, TPE, KOR for the IC-9700
    // So we currently have 5 ranges we need to deal with
    // The backend for the model should fill in the label field to explain what model it is
    // The the IC-9700 in ic7300.c for an example
    freq_range_t rx_range_list1[HAMLIB_FRQRANGESIZ];   /*!< Receive frequency range list #1 */
    freq_range_t tx_range_list1[HAMLIB_FRQRANGESIZ];   /*!< Transmit frequency range list #1 */
    freq_range_t rx_range_list2[HAMLIB_FRQRANGESIZ];   /*!< Receive frequency range list #2 */
    freq_range_t tx_range_list2[HAMLIB_FRQRANGESIZ];   /*!< Transmit frequency range list #2 */
    freq_range_t rx_range_list3[HAMLIB_FRQRANGESIZ];   /*!< Receive frequency range list #3 */
    freq_range_t tx_range_list3[HAMLIB_FRQRANGESIZ];   /*!< Transmit frequency range list #3 */
    freq_range_t rx_range_list4[HAMLIB_FRQRANGESIZ];   /*!< Receive frequency range list #4 */
    freq_range_t tx_range_list4[HAMLIB_FRQRANGESIZ];   /*!< Transmit frequency range list #4 */
    freq_range_t rx_range_list5[HAMLIB_FRQRANGESIZ];   /*!< Receive frequency range list #5 */
    freq_range_t tx_range_list5[HAMLIB_FRQRANGESIZ];   /*!< Transmit frequency range list #5 */

    struct tuning_step_list tuning_steps[HAMLIB_TSLSTSIZ];     /*!< Tuning step list */
    struct filter_list filters[HAMLIB_FLTLSTSIZ];              /*!< mode/filter table, at -6dB */

    cal_table_t str_cal;                    /*!< S-meter calibration table */
    cal_table_float_t swr_cal;              /*!< SWR meter calibration table */
    cal_table_float_t alc_cal;              /*!< ALC meter calibration table */
    cal_table_float_t rfpower_meter_cal;    /*!< RF power meter calibration table */
    cal_table_float_t comp_meter_cal;       /*!< COMP meter calibration table */
    cal_table_float_t vd_meter_cal;         /*!< Voltage meter calibration table */
    cal_table_float_t id_meter_cal;         /*!< Current draw meter calibration table */

    struct rig_spectrum_scope spectrum_scopes[HAMLIB_MAX_SPECTRUM_SCOPES]; /*!< Supported spectrum scopes. The array index must match the scope ID. Last entry must have NULL name. */
    enum rig_spectrum_mode_e spectrum_modes[HAMLIB_MAX_SPECTRUM_MODES]; /*!< Supported spectrum scope modes. Last entry must be RIG_SPECTRUM_MODE_NONE. */
    freq_t spectrum_spans[HAMLIB_MAX_SPECTRUM_SPANS];                   /*!< Supported spectrum scope frequency spans in Hz in center mode. Last entry must be 0. */
    struct rig_spectrum_avg_mode spectrum_avg_modes[HAMLIB_MAX_SPECTRUM_AVG_MODES]; /*!< Supported spectrum scope averaging modes. Last entry must have NULL name. */
    int spectrum_attenuator[HAMLIB_MAXDBLSTSIZ];    /*!< Spectrum attenuator list in dB, 0 terminated */

    const struct confparams *cfgparams; /*!< Configuration parameters. */
    const rig_ptr_t priv;               /*!< Private data. */

    /*
     * Rig API
     *
     */

    int (*rig_init)(RIG *rig);
    int (*rig_cleanup)(RIG *rig);
    int (*rig_open)(RIG *rig);
    int (*rig_close)(RIG *rig);

    /*
     *  General API commands, from most primitive to least.. :()
     *  List Set/Get functions pairs
     */

    int (*set_freq)(RIG *rig, vfo_t vfo, freq_t freq);
    int (*get_freq)(RIG *rig, vfo_t vfo, freq_t *freq);

    int (*set_mode)(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width);
    int (*get_mode)(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width);

    int (*set_vfo)(RIG *rig, vfo_t vfo);
    int (*get_vfo)(RIG *rig, vfo_t *vfo);

    int (*set_ptt)(RIG *rig, vfo_t vfo, ptt_t ptt);
    int (*get_ptt)(RIG *rig, vfo_t vfo, ptt_t *ptt);

    int (*get_dcd)(RIG *rig, vfo_t vfo, dcd_t *dcd);

    int (*set_rptr_shift)(RIG *rig, vfo_t vfo, rptr_shift_t rptr_shift);
    int (*get_rptr_shift)(RIG *rig, vfo_t vfo, rptr_shift_t *rptr_shift);

    int (*set_rptr_offs)(RIG *rig, vfo_t vfo, shortfreq_t offs);
    int (*get_rptr_offs)(RIG *rig, vfo_t vfo, shortfreq_t *offs);

    int (*set_split_freq)(RIG *rig, vfo_t vfo, freq_t tx_freq);
    int (*get_split_freq)(RIG *rig, vfo_t vfo, freq_t *tx_freq);

    int (*set_split_mode)(RIG *rig,
                          vfo_t vfo,
                          rmode_t tx_mode,
                          pbwidth_t tx_width);
    int (*get_split_mode)(RIG *rig,
                          vfo_t vfo,
                          rmode_t *tx_mode,
                          pbwidth_t *tx_width);

    int (*set_split_freq_mode)(RIG *rig,
                               vfo_t vfo,
                               freq_t tx_freq,
                               rmode_t tx_mode,
                               pbwidth_t tx_width);
    int (*get_split_freq_mode)(RIG *rig,
                               vfo_t vfo,
                               freq_t *tx_freq,
                               rmode_t *tx_mode,
                               pbwidth_t *tx_width);

    int (*set_split_vfo)(RIG *rig, vfo_t vfo, split_t split, vfo_t tx_vfo);
    int (*get_split_vfo)(RIG *rig, vfo_t vfo, split_t *split, vfo_t *tx_vfo);

    int (*set_rit)(RIG *rig, vfo_t vfo, shortfreq_t rit);
    int (*get_rit)(RIG *rig, vfo_t vfo, shortfreq_t *rit);

    int (*set_xit)(RIG *rig, vfo_t vfo, shortfreq_t xit);
    int (*get_xit)(RIG *rig, vfo_t vfo, shortfreq_t *xit);

    int (*set_ts)(RIG *rig, vfo_t vfo, shortfreq_t ts);
    int (*get_ts)(RIG *rig, vfo_t vfo, shortfreq_t *ts);

    int (*set_dcs_code)(RIG *rig, vfo_t vfo, tone_t code);
    int (*get_dcs_code)(RIG *rig, vfo_t vfo, tone_t *code);

    int (*set_tone)(RIG *rig, vfo_t vfo, tone_t tone);
    int (*get_tone)(RIG *rig, vfo_t vfo, tone_t *tone);

    int (*set_ctcss_tone)(RIG *rig, vfo_t vfo, tone_t tone);
    int (*get_ctcss_tone)(RIG *rig, vfo_t vfo, tone_t *tone);

    int (*set_dcs_sql)(RIG *rig, vfo_t vfo, tone_t code);
    int (*get_dcs_sql)(RIG *rig, vfo_t vfo, tone_t *code);

    int (*set_tone_sql)(RIG *rig, vfo_t vfo, tone_t tone);
    int (*get_tone_sql)(RIG *rig, vfo_t vfo, tone_t *tone);

    int (*set_ctcss_sql)(RIG *rig, vfo_t vfo, tone_t tone);
    int (*get_ctcss_sql)(RIG *rig, vfo_t vfo, tone_t *tone);

    int (*power2mW)(RIG *rig,
                    unsigned int *mwpower,
                    float power,
                    freq_t freq,
                    rmode_t mode);
    int (*mW2power)(RIG *rig,
                    float *power,
                    unsigned int mwpower,
                    freq_t freq,
                    rmode_t mode);

    int (*set_powerstat)(RIG *rig, powerstat_t status);
    int (*get_powerstat)(RIG *rig, powerstat_t *status);

    int (*reset)(RIG *rig, reset_t reset);

    int (*set_ant)(RIG *rig, vfo_t vfo, ant_t ant, value_t option);
    int (*get_ant)(RIG *rig, vfo_t vfo, ant_t ant, value_t *option, ant_t *ant_curr, ant_t *ant_tx, ant_t *ant_rx);

    int (*set_level)(RIG *rig, vfo_t vfo, setting_t level, value_t val);
    int (*get_level)(RIG *rig, vfo_t vfo, setting_t level, value_t *val);

    int (*set_func)(RIG *rig, vfo_t vfo, setting_t func, int status);
    int (*get_func)(RIG *rig, vfo_t vfo, setting_t func, int *status);

    int (*set_parm)(RIG *rig, setting_t parm, value_t val);
    int (*get_parm)(RIG *rig, setting_t parm, value_t *val);

    int (*set_ext_level)(RIG *rig, vfo_t vfo, hamlib_token_t token, value_t val);
    int (*get_ext_level)(RIG *rig, vfo_t vfo, hamlib_token_t token, value_t *val);

    int (*set_ext_func)(RIG *rig, vfo_t vfo, hamlib_token_t token, int status);
    int (*get_ext_func)(RIG *rig, vfo_t vfo, hamlib_token_t token, int *status);

    int (*set_ext_parm)(RIG *rig, hamlib_token_t token, value_t val);
    int (*get_ext_parm)(RIG *rig, hamlib_token_t token, value_t *val);

    int (*set_conf)(RIG *rig, hamlib_token_t token, const char *val);
    int (*get_conf)(RIG *rig, hamlib_token_t token, char *val);

    int (*send_dtmf)(RIG *rig, vfo_t vfo, const char *digits);
    int (*recv_dtmf)(RIG *rig, vfo_t vfo, char *digits, int *length);

    int (*send_morse)(RIG *rig, vfo_t vfo, const char *msg);
    int (*stop_morse)(RIG *rig, vfo_t vfo);
    int (*wait_morse)(RIG *rig, vfo_t vfo);

    int (*send_voice_mem)(RIG *rig, vfo_t vfo, int ch);
    int (*stop_voice_mem)(RIG *rig, vfo_t vfo);

    int (*set_bank)(RIG *rig, vfo_t vfo, int bank);

    int (*set_mem)(RIG *rig, vfo_t vfo, int ch);
    int (*get_mem)(RIG *rig, vfo_t vfo, int *ch);

    int (*vfo_op)(RIG *rig, vfo_t vfo, vfo_op_t op);

    int (*scan)(RIG *rig, vfo_t vfo, scan_t scan, int ch);

    int (*set_trn)(RIG *rig, int trn);
    int (*get_trn)(RIG *rig, int *trn);

    int (*decode_event)(RIG *rig);

    int (*set_channel)(RIG *rig, vfo_t vfo, const channel_t *chan);
    int (*get_channel)(RIG *rig, vfo_t vfo, channel_t *chan, int read_only);

    const char * (*get_info)(RIG *rig);

    int (*set_chan_all_cb)(RIG *rig, vfo_t vfo, chan_cb_t chan_cb, rig_ptr_t);
    int (*get_chan_all_cb)(RIG *rig, vfo_t vfo, chan_cb_t chan_cb, rig_ptr_t);

    int (*set_mem_all_cb)(RIG *rig,
                          vfo_t vfo,
                          chan_cb_t chan_cb,
                          confval_cb_t parm_cb,
                          rig_ptr_t);
    int (*get_mem_all_cb)(RIG *rig,
                          vfo_t vfo,
                          chan_cb_t chan_cb,
                          confval_cb_t parm_cb,
                          rig_ptr_t);

    int (*set_vfo_opt)(RIG *rig, int status); // only for Net Rigctl device
    int (*rig_get_vfo_info) (RIG *rig,
                             vfo_t vfo,
                             freq_t *freq,
                             rmode_t *mode,
                             pbwidth_t *width,
                             split_t *split);
    int(*set_clock) (RIG *rig, int year, int month, int day, int hour, int min, int sec, double msec, int utc_offset);
    int(*get_clock) (RIG *rig, int *year, int *month, int *day, int *hour, int *min, int *sec, double *msec, int *utc_offset);

    const char *clone_combo_set;    /*!< String describing key combination to enter load cloning mode */
    const char *clone_combo_get;    /*!< String describing key combination to enter save cloning mode */
    const char *macro_name;     /*!< Rig model macro name */

    int async_data_supported;       /*!< Indicates that rig is capable of outputting asynchronous data updates, such as transceive state updates or spectrum data. 1 if true, 0 otherwise. */
    int (*read_frame_direct)(RIG *rig,
                             size_t buffer_length,
                             const unsigned char *buffer);
    int (*is_async_frame)(RIG *rig,
                          size_t frame_length,
                          const unsigned char *frame);
    int (*process_async_frame)(RIG *rig,
                               size_t frame_length,
                               const unsigned char *frame);
// this will be used to check rigcaps structure is compatible with client
    char *hamlib_check_rig_caps;   /*!< a constant value we can check for hamlib integrity */
    int (*get_conf2)(RIG *rig, hamlib_token_t token, char *val, int val_len);
    int (*password)(RIG *rig, const char *key1); /*!< Send encrypted password if rigctld is secured with -A/--password */
    int (*set_lock_mode)(RIG *rig, int mode);
    int (*get_lock_mode)(RIG *rig, int *mode);

    short timeout_retry;    /*!< number of retries to make in case of read timeout errors, some serial interfaces may require this, 0 to use default value, -1 to disable */
    short morse_qsize;  /*!< max length of morse message rig can accept in one command */

    /* Data streaming caps: up to HAMLIB_MAX_STREAM_CAPS entries.
     * The array is publicly indexable, so its element size is fixed
     * for this ABI major. Backends can publish session-specific caps
     * during open.
     *
     * Backends declare the HARDWARE-NATIVE formats, rates and channel counts
     * in the classic fields and nothing else; the frontend derives the wider
     * effective (openable-via-conversion) view it serves to applications
     * through rig_stream_caps_at(). Applications must use that accessor, not
     * this pointer.
     *
     * Exception: a backend that fills the native_* fields too (non-zero
     * native_formats) is declaring BOTH views pre-derived, and the frontend
     * serves them verbatim. netrigctl uses this to relay the remote
     * server's authoritative effective/native split, since conversion for
     * such streams happens server-side. */
    /*! NULL or an array ending at formats == 0 or HAMLIB_MAX_STREAM_CAPS. */
    const struct rig_stream_caps *stream_caps;

    /* Data streaming API backend hooks. Only stream_open and stream_close are
     * required; the frontend drives the data path through stream->ringbuf.
     * Each remaining hook is an optional override the frontend invokes only
     * when non-NULL, otherwise applying the default noted on that hook. */

    /* Required: start device I/O for the stream (e.g. spawn the producer or
     * consumer thread that feeds or drains stream->ringbuf). */
    int (*stream_open)(RIG *rig, struct rig_stream *stream);
    /* Required: stop device I/O and free per-stream backend state. */
    int (*stream_close)(RIG *rig, struct rig_stream *stream);
    /* Optional: deliver RX samples through a custom transport (e.g. direct
     * DMA). Default reads from stream->ringbuf. */
    int (*stream_read)(RIG *rig, struct rig_stream *stream,
                       void *buffer, size_t buffer_size,
                       size_t *bytes_read, int timeout_ms,
                       struct rig_stream_read_info *info);
    /* Optional: send TX samples through a custom transport (direct-to-hardware
     * or network). Default writes to stream->ringbuf. */
    int (*stream_write)(RIG *rig, struct rig_stream *stream,
                        const void *buffer, size_t buffer_size,
                        size_t *bytes_written, int timeout_ms,
                        const struct rig_stream_write_info *info);
    /* Optional: flush a hardware TX FIFO. Default polls stream->ringbuf until
     * it is empty or the timeout expires. */
    int (*stream_drain)(RIG *rig, struct rig_stream *stream, int timeout_ms);
    /* Optional: tell the radio to stop sending. Default sets stream->paused,
     * after which the frontend withholds RX data. */
    int (*stream_pause)(RIG *rig, struct rig_stream *stream);
    /* Optional: tell the radio to resume sending. Default clears
     * stream->paused. */
    int (*stream_resume)(RIG *rig, struct rig_stream *stream);
    /* Optional: apply timed or device-specific metadata. Default applies the
     * fields via rig_set_freq()/rig_set_vfo()/PTT on the stream's VFO. */
    int (*stream_apply_metadata)(RIG *rig, struct rig_stream *stream,
                                 const struct rig_stream_metadata *meta);
    /* Optional: return the radio's sample-clock timestamp. Default returns
     * host CLOCK_REALTIME (RIG_STREAM_TIME_SRC_HOST, millisecond accuracy). */
    int (*stream_hardware_time)(RIG *rig, struct rig_stream *stream,
                                struct rig_stream_time_anchor *now);

    /* Optional: ask the radio for the position of its GPS. Called only from
     * inside rig_get_position(). */
    int (*get_position)(RIG *rig, struct rig_position *pos);

    /* Optional: ask a server for UTC now. Called with the rig's lock held, only
     * from inside rig_get_time(). */
    int (*get_time)(RIG *rig, struct rig_time *t);

//    int (*bandwidth2rig)(RIG  *rig, enum bandwidth_t bandwidth);
//    enum bandwidth_t (*rig2bandwidth)(RIG  *rig, int rigbandwidth);
};

/**
 * \brief Enumeration of all rig_ functions
 *
 */
// all functions enumerated for rig_get_function_ptr
enum rig_function_e {
    RIG_FUNCTION_INIT,
    RIG_FUNCTION_CLEANUP,
    RIG_FUNCTION_OPEN,
    RIG_FUNCTION_CLOSE,
    RIG_FUNCTION_SET_FREQ,
    RIG_FUNCTION_GET_FREQ,
    RIG_FUNCTION_SET_MODE,
    RIG_FUNCTION_GET_MODE,
    RIG_FUNCTION_SET_VFO,
    RIG_FUNCTION_GET_VFO,
    RIG_FUNCTION_SET_PTT,
    RIG_FUNCTION_GET_PTT,
    RIG_FUNCTION_GET_DCD,
    RIG_FUNCTION_SET_RPTR_SHIFT,
    RIG_FUNCTION_GET_RPTR_SHIFT,
    RIG_FUNCTION_SET_RPTR_OFFS,
    RIG_FUNCTION_GET_RPTR_OFFS,
    RIG_FUNCTION_SET_SPLIT_FREQ,
    RIG_FUNCTION_GET_SPLIT_FREQ,
    RIG_FUNCTION_SET_SPLIT_MODE,
    RIG_FUNCTION_SET_SPLIT_FREQ_MODE,
    RIG_FUNCTION_GET_SPLIT_FREQ_MODE,
    RIG_FUNCTION_SET_SPLIT_VFO,
    RIG_FUNCTION_GET_SPLIT_VFO,
    RIG_FUNCTION_SET_RIT,
    RIG_FUNCTION_GET_RIT,
    RIG_FUNCTION_SET_XIT,
    RIG_FUNCTION_GET_XIT,
    RIG_FUNCTION_SET_TS,
    RIG_FUNCTION_GET_TS,
    RIG_FUNCTION_SET_DCS_CODE,
    RIG_FUNCTION_GET_DCS_CODE,
    RIG_FUNCTION_SET_TONE,
    RIG_FUNCTION_GET_TONE,
    RIG_FUNCTION_SET_CTCSS_TONE,
    RIG_FUNCTION_GET_CTCSS_TONE,
    RIG_FUNCTION_SET_DCS_SQL,
    RIG_FUNCTION_GET_DCS_SQL,
    RIG_FUNCTION_SET_TONE_SQL,
    RIG_FUNCTION_GET_TONE_SQL,
    RIG_FUNCTION_SET_CTCSS_SQL,
    RIG_FUNCTION_GET_CTCSS_SQL,
    RIG_FUNCTION_POWER2MW,
    RIG_FUNCTION_MW2POWER,
    RIG_FUNCTION_SET_POWERSTAT,
    RIG_FUNCTION_GET_POWERSTAT,
    RIG_FUNCTION_RESET,
    RIG_FUNCTION_SET_ANT,
    RIG_FUNCTION_GET_ANT,
    RIG_FUNCTION_SET_LEVEL,
    RIG_FUNCTION_GET_LEVEL,
    RIG_FUNCTION_SET_FUNC,
    RIG_FUNCTION_GET_FUNC,
    RIG_FUNCTION_SET_PARM,
    RIG_FUNCTION_GET_PARM,
    RIG_FUNCTION_SET_EXT_LEVEL,
    RIG_FUNCTION_GET_EXT_LEVEL,
    RIG_FUNCTION_SET_EXT_FUNC,
    RIG_FUNCTION_GET_EXT_FUNC,
    RIG_FUNCTION_SET_EXT_PARM,
    RIG_FUNCTION_GET_EXT_PARM,
    RIG_FUNCTION_SET_CONF,
    RIG_FUNCTION_GET_CONF,
    RIG_FUNCTION_SEND_DTMF,
    RIG_FUNCTION_SEND_MORSE,
    RIG_FUNCTION_STOP_MORSE,
    RIG_FUNCTION_WAIT_MORSE,
    RIG_FUNCTION_SEND_VOICE_MEM,
    RIG_FUNCTION_SET_BANK,
    RIG_FUNCTION_SET_MEM,
    RIG_FUNCTION_GET_MEM,
    RIG_FUNCTION_VFO_OP,
    RIG_FUNCTION_SCAN,
    RIG_FUNCTION_SET_TRN,
    RIG_FUNCTION_GET_TRN,
    RIG_FUNCTION_DECODE_EVENT,
    RIG_FUNCTION_SET_CHANNEL,
    RIG_FUNCTION_GET_CHANNEL,
    RIG_FUNCTION_GET_INFO,
    RIG_FUNCTION_SET_CHAN_ALL_CB,
    RIG_FUNCTION_GET_CHAN_ALL_CB,
    RIG_FUNCTION_SET_MEM_ALL_CB,
    RIG_FUNCTION_GET_MEM_ALL_CB,
    RIG_FUNCTION_SET_VFO_OPT,
    RIG_FUNCTION_READ_FRAME_DIRECT,
    RIG_FUNCTION_IS_ASYNC_FRAME,
    RIG_FUNCTION_PROCESS_ASYNC_FRAME,
    RIG_FUNCTION_GET_CONF2,
    RIG_FUNCTION_STOP_VOICE_MEM,
};

/**
 * \brief Function to return pointer to rig_* function
 *
 */
extern HAMLIB_EXPORT (void *) rig_get_function_ptr(rig_model_t rig_model, enum rig_function_e rig_function);

/**
 * \brief Enumeration of rig->caps values
 *
 */
// values enumerated for rig->caps values
enum rig_caps_int_e {
    RIG_CAPS_TARGETABLE_VFO,
    RIG_CAPS_RIG_MODEL,
    RIG_CAPS_PORT_TYPE,
    RIG_CAPS_PTT_TYPE,
    RIG_CAPS_HAS_GET_LEVEL,
    RIG_CAPS_HAS_SET_LEVEL,
};

enum rig_caps_cptr_e {
    RIG_CAPS_VERSION_CPTR,
    RIG_CAPS_MFG_NAME_CPTR,
    RIG_CAPS_MODEL_NAME_CPTR,
    RIG_CAPS_STATUS_CPTR
};

/**
 * \brief Function to return int value from rig->caps
 * Does not support > 32-bit rig_caps values
 */
extern HAMLIB_EXPORT (uint64_t) rig_get_caps_int(rig_model_t rig_model, enum rig_caps_int_e rig_caps);

/**
 * \brief Function to return char pointer value from rig->caps
 *
 */
extern HAMLIB_EXPORT (const char *) rig_get_caps_cptr(rig_model_t rig_model, enum rig_caps_cptr_e rig_caps);

struct hamlib_async_pipe;

typedef struct hamlib_async_pipe hamlib_async_pipe_t;

/* Macros to access data structures/pointers
 * See Github issues #487, #536, #1420, #1445, #1452
 */
#if defined(IN_HAMLIB)
/* Port access macros defined here for backend
 *   pass-thru to basic I/O routines.
 * For all others see the appropriate include files.
 */
#define RIGPORT(r) ((r)->rigport_addr)
#define PTTPORT(r) ((r)->pttport_addr)
#define DCDPORT(r) ((r)->dcdport_addr)
#define AMPPORT(a) ((a)->ampport_addr)
#define ROTPORT(r) ((r)->rotport_addr)
#define ROTPORT2(r) ((r)->rotport2_addr)
#endif

/* Index parameters for {rig|amp|rot}_data_pointer() */
typedef enum {
    RIG_PTRX_NONE=0,
    RIG_PTRX_RIGPORT,
    RIG_PTRX_PTTPORT,
    RIG_PTRX_DCDPORT,
    RIG_PTRX_CACHE,
    RIG_PTRX_AMPPORT,
    RIG_PTRX_ROTPORT,
    RIG_PTRX_ROTPORT2,
    RIG_PTRX_STATE,
    RIG_PTRX_AMPSTATE,
    RIG_PTRX_ROTSTATE,
// New entries go directly above this line====================
    RIG_PTRX_MAXIMUM
} rig_ptrx_t;

#define HAMLIB_ELAPSED_GET 0
#define HAMLIB_ELAPSED_SET 1
#define HAMLIB_ELAPSED_INVALIDATE 2

#define HAMLIB_CACHE_ALWAYS (-1) /*!< value to set cache timeout to always use cache */

typedef enum {
    HAMLIB_CACHE_ALL, // to set all cache timeouts at once
    HAMLIB_CACHE_VFO,
    HAMLIB_CACHE_FREQ,
    HAMLIB_CACHE_MODE,
    HAMLIB_CACHE_PTT,
    HAMLIB_CACHE_SPLIT,
    HAMLIB_CACHE_WIDTH
} hamlib_cache_t;

typedef enum {
    TWIDDLE_OFF,
    TWIDDLE_ON
} twiddle_state_t;


typedef unsigned int rig_comm_status_t;

#define RIG_COMM_STATUS_OK            0x00
#define RIG_COMM_STATUS_CONNECTING    0x01
#define RIG_COMM_STATUS_DISCONNECTED  0x02
#define RIG_COMM_STATUS_TERMINATED    0x03
#define RIG_COMM_STATUS_WARNING       0x04
#define RIG_COMM_STATUS_ERROR         0x05

/**
 * \brief Why the communication status last changed.
 *
 * Qualifies #rig_comm_status_t: the status says the link is down, this says
 * what brought it down. Backends that can distinguish the causes set it when
 * they set the status; the rest leave it #RIG_COMM_REASON_NONE.
 */
typedef unsigned int rig_comm_reason_t;

#define RIG_COMM_REASON_NONE            0x00  /*!< Not known or not applicable */
#define RIG_COMM_REASON_PEER_DISCONNECT 0x01  /*!< The rig ended the session */
#define RIG_COMM_REASON_LINK_TIMEOUT    0x02  /*!< The rig stopped responding */
#define RIG_COMM_REASON_SOCKET_ERROR    0x03  /*!< The transport reported an error */
#define RIG_COMM_REASON_AUTH_FAILED     0x04  /*!< The rig rejected the credentials */


//! @cond Doxygen_Suppress
typedef int (*vprintf_cb_t)(enum rig_debug_level_e,
                            rig_ptr_t,
                            const char *,
                            va_list);

typedef int (*freq_cb_t)(RIG *, vfo_t, freq_t, rig_ptr_t);
typedef int (*mode_cb_t)(RIG *, vfo_t, rmode_t, pbwidth_t, rig_ptr_t);
typedef int (*vfo_cb_t)(RIG *, vfo_t, rig_ptr_t);
typedef int (*ptt_cb_t)(RIG *, vfo_t, ptt_t, rig_ptr_t);
typedef int (*dcd_cb_t)(RIG *, vfo_t, dcd_t, rig_ptr_t);
typedef int (*pltune_cb_t)(RIG *,
                           vfo_t, freq_t *,
                           rmode_t *,
                           pbwidth_t *,
                           rig_ptr_t);
typedef int (*spectrum_cb_t)(RIG *,
                             struct rig_spectrum_line *,
                             rig_ptr_t);

//! @endcond
/**
 * \brief Callback functions and args for rig event.
 *
 * Some rigs are able to notify the host computer the operator changed
 * the freq/mode from the front panel, depressed a button, etc.
 *
 * Events from the rig are received through async io,
 * so callback functions will be called from the SIGIO sighandler context.
 *
 * Don't set these fields directly, use rig_set_freq_callback() et. al. instead.
 *
 * Callbacks suit event based programming very well,
 * really appropriate in a GUI.
 *
 * \sa rig_set_dcd_callback(), rig_set_freq_callback(), rig_set_mode_callback(),
 *     rig_set_pltune_callback(), rig_set_ptt_callback(), rig_set_spectrum_callback(),
 *     rig_set_vfo_callback()
 */
// Do NOT add/remove from this structure -- it will break DLL backwards compatibility
struct rig_callbacks {
    freq_cb_t freq_event;   /*!< Frequency change event */
    rig_ptr_t freq_arg;     /*!< Frequency change argument */
    mode_cb_t mode_event;   /*!< Mode change event */
    rig_ptr_t mode_arg;     /*!< Mode change argument */
    vfo_cb_t vfo_event;     /*!< VFO change event */
    rig_ptr_t vfo_arg;      /*!< VFO change argument */
    ptt_cb_t ptt_event;     /*!< PTT change event */
    rig_ptr_t ptt_arg;      /*!< PTT change argument */
    dcd_cb_t dcd_event;     /*!< DCD change event */
    rig_ptr_t dcd_arg;      /*!< DCD change argument */
    pltune_cb_t pltune;     /*!< Pipeline tuning module freq/mode/width callback */
    rig_ptr_t pltune_arg;   /*!< Pipeline tuning argument */
    spectrum_cb_t spectrum_event; /*!< Spectrum line reception event */
    rig_ptr_t spectrum_arg; /*!< Spectrum line reception argument */
    /* etc.. */
};


/**
 * \brief The Rig structure
 *
 * This is the master data structure, acting as a handle for the controlled
 * rig. A pointer to this structure is returned by the rig_init() API
 * function and is passed as a parameter to every rig specific API call.
 *
 * \sa rig_init(), rig_caps(), rig_state()
 */
struct s_rig {
    struct rig_caps *caps;          /*!< Pointer to rig capabilities (read only) */
    struct rig_callbacks callbacks; /*!< registered event callbacks */
/* Data after this line is for hamlib internal use only,
 *  and should *NOT* be referenced by applications, as layout will change!
 */
    HL_PRIVATE
    struct rig_cache *cache_addr;   /*!< address of rig_cache buffer */
    HL_PRIVATE
    hamlib_port_t *rigport_addr;    /*!< address of rig control (CAT) port struct */
    HL_PRIVATE
    hamlib_port_t *pttport_addr;    /*!< address of PTT control port struct */
    HL_PRIVATE
    hamlib_port_t *dcdport_addr;    /*!< address of DCD control port struct */
    HL_PRIVATE
    struct rig_state *state_addr;   /*!< address of rig_state struct */
    HL_PRIVATE
    struct rig_private *private_addr; /*!< address of the core's private per-rig data */
};



/* --------------- API function prototypes -----------------*/

//! @cond Doxygen_Suppress

extern HAMLIB_EXPORT(RIG *) rig_init(rig_model_t rig_model);
extern HAMLIB_EXPORT(int) rig_open(RIG *rig);

/*
 *  General API commands, from most primitive to least.. :()
 *  List Set/Get functions pairs
 */

extern HAMLIB_EXPORT(int)
rig_flush_force(hamlib_port_t *port, int flush_async_data);

extern HAMLIB_EXPORT(int)
rig_flush(hamlib_port_t *port);

extern HAMLIB_EXPORT(void)
rig_lock(RIG *rig, int lock);

#if BUILTINFUNC
#define rig_set_freq(r,v,f) rig_set_freq(r,v,f,__builtin_FUNCTION())
extern HAMLIB_EXPORT(int)
rig_set_freq(RIG *rig,
             vfo_t vfo,
             freq_t freq, const char*);
#else
extern HAMLIB_EXPORT(int)
rig_set_freq(RIG *rig,
             vfo_t vfo,
             freq_t freq);
#endif
#if BUILTINFUNC
#define rig_get_freq(r,v,f) rig_get_freq(r,v,f,__builtin_FUNCTION())
extern HAMLIB_EXPORT(int)
rig_get_freq(RIG *rig,
             vfo_t vfo,
             freq_t *freq, const char*);
#else
extern HAMLIB_EXPORT(int)
rig_get_freq(RIG *rig,
             vfo_t vfo,
             freq_t *freq);
#endif

extern HAMLIB_EXPORT(int)
rig_set_mode(RIG *rig,
             vfo_t vfo,
             rmode_t mode,
             pbwidth_t width);
extern HAMLIB_EXPORT(int)
rig_get_mode(RIG *rig,
             vfo_t vfo,
             rmode_t *mode,
             pbwidth_t *width);

#if BUILTINFUNC
#define rig_set_vfo(r,v) rig_set_vfo(r,v,__builtin_FUNCTION())
extern HAMLIB_EXPORT(int)
rig_set_vfo(RIG *rig,
            vfo_t vfo, const char *func);
#else
extern HAMLIB_EXPORT(int)
rig_set_vfo(RIG *rig,
            vfo_t vfo);
#endif
extern HAMLIB_EXPORT(int)
rig_get_vfo(RIG *rig,
            vfo_t *vfo);

extern HAMLIB_EXPORT(int)
rig_get_vfo_info(RIG *rig,
                 vfo_t vfo,
                 freq_t *freq,
                 rmode_t *mode,
                 pbwidth_t *width,
                 split_t *split,
                 int *satmode);

extern HAMLIB_EXPORT(int)
rig_get_vfo_list(RIG *rig, char *buf, int buflen);

extern HAMLIB_EXPORT(int)
netrigctl_get_vfo_mode(RIG *rig);

extern HAMLIB_EXPORT(int)
rig_set_ptt(RIG *rig,
            vfo_t vfo,
            ptt_t ptt);
extern HAMLIB_EXPORT(int)
rig_get_ptt(RIG *rig,
            vfo_t vfo,
            ptt_t *ptt);

extern HAMLIB_EXPORT(int)
rig_get_dcd(RIG *rig,
            vfo_t vfo,
            dcd_t *dcd);

extern HAMLIB_EXPORT(int)
rig_set_rptr_shift(RIG *rig,
                   vfo_t vfo,
                   rptr_shift_t rptr_shift);
extern HAMLIB_EXPORT(int)
rig_get_rptr_shift(RIG *rig,
                   vfo_t vfo,
                   rptr_shift_t *rptr_shift);

extern HAMLIB_EXPORT(int)
rig_set_rptr_offs(RIG *rig,
                  vfo_t vfo,
                  shortfreq_t rptr_offs);
extern HAMLIB_EXPORT(int)
rig_get_rptr_offs(RIG *rig,
                  vfo_t vfo,
                  shortfreq_t *rptr_offs);

extern HAMLIB_EXPORT(int)
rig_set_ctcss_tone(RIG *rig,
                   vfo_t vfo,
                   tone_t tone);
extern HAMLIB_EXPORT(int)
rig_get_ctcss_tone(RIG *rig,
                   vfo_t vfo,
                   tone_t *tone);

extern HAMLIB_EXPORT(int)
rig_set_dcs_code(RIG *rig,
                 vfo_t vfo,
                 tone_t code);
extern HAMLIB_EXPORT(int)
rig_get_dcs_code(RIG *rig,
                 vfo_t vfo,
                 tone_t *code);

extern HAMLIB_EXPORT(int)
rig_set_ctcss_sql(RIG *rig,
                  vfo_t vfo,
                  tone_t tone);
extern HAMLIB_EXPORT(int)
rig_get_ctcss_sql(RIG *rig,
                  vfo_t vfo,
                  tone_t *tone);

extern HAMLIB_EXPORT(int)
rig_set_dcs_sql(RIG *rig,
                vfo_t vfo,
                tone_t code);
extern HAMLIB_EXPORT(int)
rig_get_dcs_sql(RIG *rig,
                vfo_t vfo,
                tone_t *code);

extern HAMLIB_EXPORT(int)
rig_set_split_freq(RIG *rig,
                   vfo_t vfo,
                   freq_t tx_freq);
extern HAMLIB_EXPORT(int)
rig_get_split_freq(RIG *rig,
                   vfo_t vfo,
                   freq_t *tx_freq);

extern HAMLIB_EXPORT(int)
rig_set_split_mode(RIG *rig,
                   vfo_t vfo,
                   rmode_t tx_mode,
                   pbwidth_t tx_width);
extern HAMLIB_EXPORT(int)
rig_get_split_mode(RIG *rig,
                   vfo_t vfo,
                   rmode_t *tx_mode,
                   pbwidth_t *tx_width);

extern HAMLIB_EXPORT(int)
rig_set_split_freq_mode(RIG *rig,
                        vfo_t vfo,
                        freq_t tx_freq,
                        rmode_t tx_mode,
                        pbwidth_t tx_width);
extern HAMLIB_EXPORT(int)
rig_get_split_freq_mode(RIG *rig,
                        vfo_t vfo,
                        freq_t *tx_freq,
                        rmode_t *tx_mode,
                        pbwidth_t *tx_width);

extern HAMLIB_EXPORT(int)
rig_set_split_vfo(RIG *rig,
                  vfo_t rx_vfo,
                  split_t split,
                  vfo_t tx_vfo);
extern HAMLIB_EXPORT(int)
rig_get_split_vfo(RIG *rig,
                  vfo_t rx_vfo,
                  split_t *split,
                  vfo_t *tx_vfo);

extern HAMLIB_EXPORT(int)
rig_set_rit(RIG *rig,
            vfo_t vfo,
            shortfreq_t rit);
extern HAMLIB_EXPORT(int)
rig_get_rit(RIG *rig,
            vfo_t vfo,
            shortfreq_t *rit);

extern HAMLIB_EXPORT(int)
rig_set_xit(RIG *rig,
            vfo_t vfo,
            shortfreq_t xit);
extern HAMLIB_EXPORT(int)
rig_get_xit(RIG *rig,
            vfo_t vfo,
            shortfreq_t *xit);

extern HAMLIB_EXPORT(int)
rig_set_ts(RIG *rig,
           vfo_t vfo,
           shortfreq_t ts);
extern HAMLIB_EXPORT(int)
rig_get_ts(RIG *rig,
           vfo_t vfo,
           shortfreq_t *ts);

extern HAMLIB_EXPORT(int)
rig_power2mW(RIG *rig,
             unsigned int *mwpower,
             float power,
             freq_t freq,
             rmode_t mode);
extern HAMLIB_EXPORT(int)
rig_mW2power(RIG *rig,
             float *power,
             unsigned int mwpower,
             freq_t freq,
             rmode_t mode);

extern HAMLIB_EXPORT(shortfreq_t)
rig_get_resolution(RIG *rig,
                   rmode_t mode);

extern HAMLIB_EXPORT(int)
rig_set_level(RIG *rig,
              vfo_t vfo,
              setting_t level,
              value_t val);
extern HAMLIB_EXPORT(int)
rig_get_level(RIG *rig,
              vfo_t vfo,
              setting_t level,
              value_t *val);

#define rig_get_strength(r,v,s) rig_get_level((r),(v),RIG_LEVEL_STRENGTH, (value_t*)(s))

extern HAMLIB_EXPORT(int)
rig_set_parm(RIG *rig,
             setting_t parm,
             value_t val);
extern HAMLIB_EXPORT(int)
rig_get_parm(RIG *rig,
             setting_t parm,
             value_t *val);

extern HAMLIB_EXPORT(int)
rig_set_conf(RIG *rig,
             hamlib_token_t token,
             const char *val);
// deprecating rig_get_conf
HL_DEPRECATED extern HAMLIB_EXPORT(int)
rig_get_conf(RIG *rig,
             hamlib_token_t token,
             char *val);
extern HAMLIB_EXPORT(int)
rig_get_conf2(RIG *rig,
              hamlib_token_t token,
              char *val,
              int val_len);

extern HAMLIB_EXPORT(int)
rig_set_powerstat(RIG *rig,
                  powerstat_t status);
extern HAMLIB_EXPORT(int)
rig_get_powerstat(RIG *rig,
                  powerstat_t *status);

extern HAMLIB_EXPORT(int)
rig_reset(RIG *rig,
          reset_t reset);   /* dangerous! */

extern HAMLIB_EXPORT(int)
rig_set_ext_level(RIG *rig,
                  vfo_t vfo,
                  hamlib_token_t token,
                  value_t val);
extern HAMLIB_EXPORT(int)
rig_get_ext_level(RIG *rig,
                  vfo_t vfo,
                  hamlib_token_t token,
                  value_t *val);

extern HAMLIB_EXPORT(int)
rig_set_ext_func(RIG *rig,
                vfo_t vfo,
                hamlib_token_t token,
                int status);
extern HAMLIB_EXPORT(int)
rig_get_ext_func(RIG *rig,
                 vfo_t vfo,
                 hamlib_token_t token,
                 int *status);

extern HAMLIB_EXPORT(int)
rig_set_ext_parm(RIG *rig,
                 hamlib_token_t token,
                 value_t val);
extern HAMLIB_EXPORT(int)
rig_get_ext_parm(RIG *rig,
                 hamlib_token_t token,
                 value_t *val);

extern HAMLIB_EXPORT(int)
rig_ext_func_foreach(RIG *rig,
                     int (*cfunc)(RIG *, const struct confparams *, rig_ptr_t),
                     rig_ptr_t data);
extern HAMLIB_EXPORT(int)
rig_ext_level_foreach(RIG *rig,
                      int (*cfunc)(RIG *, const struct confparams *, rig_ptr_t),
                      rig_ptr_t data);
extern HAMLIB_EXPORT(int)
rig_ext_parm_foreach(RIG *rig,
                     int (*cfunc)(RIG *, const struct confparams *, rig_ptr_t),
                     rig_ptr_t data);

extern HAMLIB_EXPORT(const struct confparams *)
rig_ext_lookup(RIG *rig,
               const char *name);

extern HAMLIB_EXPORT(const struct confparams *)
rig_ext_lookup_tok(RIG *rig,
                   hamlib_token_t token);
extern HAMLIB_EXPORT(hamlib_token_t)
rig_ext_token_lookup(RIG *rig,
                     const char *name);


extern HAMLIB_EXPORT(int)
rig_token_foreach(RIG *rig,
                  int (*cfunc)(const struct confparams *, rig_ptr_t),
                  rig_ptr_t data);

extern HAMLIB_EXPORT(const struct confparams *)
rig_confparam_lookup(RIG *rig,
                     const char *name);
extern HAMLIB_EXPORT(hamlib_token_t)
rig_token_lookup(RIG *rig,
                 const char *name);

extern HAMLIB_EXPORT(int)
rig_close(RIG *rig);

extern HAMLIB_EXPORT(int)
rig_cleanup(RIG *rig);

extern HAMLIB_EXPORT(int)
rig_set_ant(RIG *rig,
            vfo_t vfo,
            ant_t ant,  /* antenna */
            value_t option);  /* optional ant info */
extern HAMLIB_EXPORT(int)
rig_get_ant(RIG *rig,
            vfo_t vfo,
            ant_t ant,
            value_t *option,
            ant_t *ant_curr,
            ant_t *ant_tx,
            ant_t *ant_rx);

extern HAMLIB_EXPORT(setting_t)
rig_has_get_level(RIG *rig,
                  setting_t level);
extern HAMLIB_EXPORT(setting_t)
rig_has_set_level(RIG *rig,
                  setting_t level);

extern HAMLIB_EXPORT(setting_t)
rig_has_get_parm(RIG *rig,
                 setting_t parm);
extern HAMLIB_EXPORT(setting_t)
rig_has_set_parm(RIG *rig,
                 setting_t parm);

extern HAMLIB_EXPORT(setting_t)
rig_has_get_func(RIG *rig,
                 setting_t func);
extern HAMLIB_EXPORT(setting_t)
rig_has_set_func(RIG *rig,
                 setting_t func);

extern HAMLIB_EXPORT(int)
rig_set_func(RIG *rig,
             vfo_t vfo,
             setting_t func,
             int status);
extern HAMLIB_EXPORT(int)
rig_get_func(RIG *rig,
             vfo_t vfo,
             setting_t func,
             int *status);

extern HAMLIB_EXPORT(int)
rig_send_dtmf(RIG *rig,
              vfo_t vfo,
              const char *digits);
extern HAMLIB_EXPORT(int)
rig_recv_dtmf(RIG *rig,
              vfo_t vfo,
              char *digits,
              int *length);

extern HAMLIB_EXPORT(int)
rig_send_morse(RIG *rig,
               vfo_t vfo,
               const char *msg);

extern HAMLIB_EXPORT(int)
rig_stop_morse(RIG *rig,
               vfo_t vfo);

extern HAMLIB_EXPORT(int)
rig_wait_morse(RIG *rig,
               vfo_t vfo);

extern HAMLIB_EXPORT(int)
rig_send_voice_mem(RIG *rig,
                   vfo_t vfo,
                   int ch);

extern HAMLIB_EXPORT(int)
rig_stop_voice_mem(RIG *rig,
                   vfo_t vfo);

extern HAMLIB_EXPORT(int)
rig_set_bank(RIG *rig,
             vfo_t vfo,
             int bank);

extern HAMLIB_EXPORT(int)
rig_set_mem(RIG *rig,
            vfo_t vfo,
            int ch);
extern HAMLIB_EXPORT(int)
rig_get_mem(RIG *rig,
            vfo_t vfo,
            int *ch);

extern HAMLIB_EXPORT(int)
rig_vfo_op(RIG *rig,
           vfo_t vfo,
           vfo_op_t op);

extern HAMLIB_EXPORT(vfo_op_t)
rig_has_vfo_op(RIG *rig,
               vfo_op_t op);

extern HAMLIB_EXPORT(int)
rig_scan(RIG *rig,
         vfo_t vfo,
         scan_t scan,
         int ch);

extern HAMLIB_EXPORT(scan_t)
rig_has_scan(RIG *rig,
             scan_t scan);

extern HAMLIB_EXPORT(int)
rig_set_channel(RIG *rig,
                vfo_t vfo,
                const channel_t *chan); /* mem */
extern HAMLIB_EXPORT(int)
rig_get_channel(RIG *rig,
                vfo_t vfo,
                channel_t *chan,
                int read_only);

extern HAMLIB_EXPORT(int)
rig_set_chan_all(RIG *rig,
                 vfo_t vfo,
                 const channel_t chans[]);
extern HAMLIB_EXPORT(int)
rig_get_chan_all(RIG *rig,
                 vfo_t vfo,
                 channel_t chans[]);

extern HAMLIB_EXPORT(int)
rig_set_chan_all_cb(RIG *rig,
                    vfo_t vfo,
                    chan_cb_t chan_cb,
                    rig_ptr_t);
extern HAMLIB_EXPORT(int)
rig_get_chan_all_cb(RIG *rig,
                    vfo_t vfo,
                    chan_cb_t chan_cb,
                    rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_mem_all_cb(RIG *rig,
                   vfo_t vfo,
                   chan_cb_t chan_cb,
                   confval_cb_t parm_cb,
                   rig_ptr_t);
extern HAMLIB_EXPORT(int)
rig_get_mem_all_cb(RIG *rig,
                   vfo_t vfo,
                   chan_cb_t chan_cb,
                   confval_cb_t parm_cb,
                   rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_mem_all(RIG *rig,
                vfo_t vfo,
                const channel_t *chan,
                const struct confparams *,
                const value_t *);
extern HAMLIB_EXPORT(int)
rig_get_mem_all(RIG *rig,
                vfo_t vfo,
                channel_t *chan,
                const struct confparams *,
                value_t *);

extern HAMLIB_EXPORT(const chan_t *)
rig_lookup_mem_caps(RIG *rig,
                    int ch);

extern HAMLIB_EXPORT(int)
rig_mem_count(RIG *rig);

HL_DEPRECATED
extern HAMLIB_EXPORT(int)
rig_set_trn(RIG *rig,
            int trn);
HL_DEPRECATED
extern HAMLIB_EXPORT(int)
rig_get_trn(RIG *rig,
            int *trn);

extern HAMLIB_EXPORT(int)
rig_set_freq_callback(RIG *,
                      freq_cb_t,
                      rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_mode_callback(RIG *,
                      mode_cb_t,
                      rig_ptr_t);
extern HAMLIB_EXPORT(int)
rig_set_vfo_callback(RIG *,
                     vfo_cb_t,
                     rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_ptt_callback(RIG *,
                     ptt_cb_t,
                     rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_dcd_callback(RIG *,
                     dcd_cb_t,
                     rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_pltune_callback(RIG *,
                        pltune_cb_t,
                        rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_set_spectrum_callback(RIG *,
                          spectrum_cb_t,
                          rig_ptr_t);

/* Audio and I/Q streaming API */

/*!
 * \brief Number of streaming capability descriptors a rig advertises.
 * \return the count (0 if the rig has no streaming caps or is NULL).
 */
extern HAMLIB_EXPORT(int)
rig_stream_caps_count(RIG *rig);

/*!
 * \brief Access the i-th streaming capability descriptor of \a rig.
 *
 * The returned descriptor carries both capability views: the classic
 * fields (formats, sample_rates, channels) hold the EFFECTIVE
 * set — every configuration rig_stream_open() will serve, conversions
 * included — and the native_* fields hold the hardware-native truth.
 * A request inside the effective but outside the native set is served
 * through conversion; see RIG_STREAM_CONV_*, rig_stream_get_conversions()
 * and rig_stream_config.require_native.
 *
 * The returned pointer is owned by the library and is valid for the lifetime
 * of \a rig. Its contents are immutable — treat it as read-only. The caller
 * MUST NOT free it; to retain values, copy the fields out.
 *
 * \return the i-th descriptor, or NULL if \a index is out of range
 *         (see rig_stream_caps_count()).
 */
extern HAMLIB_EXPORT(const struct rig_stream_caps *)
rig_stream_caps_at(RIG *rig, int index);

/*!
 * \brief Report the active conversion stages of an open stream.
 *
 * Returns the RIG_STREAM_CONV_* bitmask describing what runs between the
 * hardware and this stream. RIG_STREAM_CONV_NONE (0) means a native
 * stream: bytes pass untouched. The value is set at open and constant for
 * the stream's lifetime. For a network rig (netrigctl) the conversion
 * runs on the server, and this reports the server's value.
 *
 * \return the bitmask (>= 0), or -RIG_EINVAL on a NULL stream.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_conversions(const rig_stream_t *stream);

/*!
 * \brief Allocate a zeroed stream configuration owned by the library.
 *
 * Applications MUST obtain a \c rig_stream_config through this call rather
 * than allocating one themselves, and release it with
 * rig_stream_config_free(). Because the library allocates the buffer, it is
 * always sized to the library's own view of the struct, so fields appended
 * to the struct in later releases stay ABI-compatible: an application that
 * only sets the fields it knows keeps working against a newer or older
 * library. Every unset field is 0, which selects the built-in default for
 * that field.
 *
 * \return a new zeroed configuration, or NULL on allocation failure.
 */
extern HAMLIB_EXPORT(struct rig_stream_config *)
rig_stream_config_alloc(void);

/*!
 * \brief Free a configuration returned by rig_stream_config_alloc().
 *
 * A NULL pointer is a no-op. The configuration may be freed as soon as
 * rig_stream_open() returns; the stream keeps its own copy.
 */
extern HAMLIB_EXPORT(void)
rig_stream_config_free(struct rig_stream_config *config);

/*!
 * \brief Open a data stream on \a rig from an allocated configuration.
 *
 * \a config must come from rig_stream_config_alloc(). Its \c struct_size
 * must cover \c channels and cannot split a known field.
 * Missing fields default to zero and unknown trailing fields are ignored.
 * \a config->format must be a single supported RIG_STREAM_FORMAT_* bit.
 * On success \a *stream receives the opaque handle. Release it with
 * rig_stream_close(). You may free \a config as soon as this call returns.
 *
 * A request that the backend cannot serve natively but the frontend can
 * convert to is opened through conversion (see RIG_STREAM_CONV_* and
 * rig_stream_get_conversions()), unless \a config->require_native lists the
 * stage in question: any stage both required native and needed by the request
 * refuses the open with -RIG_ENAVAIL, which is why that code is distinct from
 * the -RIG_EINVAL of an outright unservable request.
 *
 * \return RIG_OK, or a negative error (-RIG_EINVAL for a bad config/format,
 *         -RIG_ENAVAIL if serving the request would install a conversion
 *         stage listed in \a config->require_native, -RIG_ENIMPL if the
 *         backend has no streaming, and backend errors).
 */
extern HAMLIB_EXPORT(int)
rig_stream_open(RIG *rig,
                const struct rig_stream_config *config,
                rig_stream_t **stream);

/*!
 * \brief Close a stream opened with rig_stream_open() and free it.
 *
 * Wakes any thread blocked in rig_stream_read() or
 * rig_stream_wait_write_status() and waits for it to return before the handle
 * is destroyed, so a close may race an in-flight blocking call safely. The
 * handle is freed even when the backend close fails and must not be used
 * again after this returns; do not retry close on that handle.
 *
 * \return RIG_OK, a backend close error, or -RIG_EINVAL for NULL or a
 * live stream not registered with this rig. Freed handles are invalid.
 */
extern HAMLIB_EXPORT(int)
rig_stream_close(RIG *rig,
                 rig_stream_t *stream);

/*!
 * \brief Read up to \a buffer_size bytes of RX stream data.
 *
 * \a timeout_ms < 0 blocks until data arrives or the stream closes; 0 polls
 * without blocking; > 0 bounds the wait. \a *bytes_read is set to the byte
 * count (0 on timeout). \a info, when non-NULL, is filled with per-read
 * position/drop/time details. A paused stream returns -RIG_ETIMEOUT with
 * \a *bytes_read == 0. Muted raw streams return silence (0x80 for
 * unsigned 8-bit samples, zero for signed and floating-point samples).
 *
 * \return RIG_OK on data, -RIG_ETIMEOUT if none arrived in time,
 *         -RIG_ENAVAIL if the stream is closing, -RIG_EINVAL on bad args.
 */
extern HAMLIB_EXPORT(int)
rig_stream_read(RIG *rig,
                rig_stream_t *stream,
                void *buffer,
                size_t buffer_size,
                size_t *bytes_read,
                int timeout_ms,
                struct rig_stream_read_info *info);

/*!
 * \brief Write \a buffer_size bytes of TX stream data.
 *
 * \a timeout_ms follows the same < 0 / 0 / > 0 convention as
 * rig_stream_read(). For PCM, supply whole frames in the application
 * format. A misaligned request returns -RIG_EINVAL with zero progress
 * and leaves the burst unchanged. Local writes preserve unread audio.
 * \a *bytes_written counts the accepted prefix in input bytes, even on
 * error. Retry only the remaining input when the status permits. Over
 * netrigctl, acceptance means submission to the local UDP socket. It does
 * not guarantee delivery to the radio.
 *
 * A non-NULL \a info can carry a scheduled time and burst flags. Supply
 * the time and SOB until the first frame is accepted. Include EOB on each
 * attempt that offers the final frame. A short write does not commit EOB.
 * To discard the rest of an open burst, send a zero-length EOB with a
 * valid buffer pointer and codec_frame_samples set to zero.
 *
 * Conversion may retain one bounded slice of accepted output while the TX
 * ring is full. The consumer refills the ring from that slice as space
 * becomes available. A rate converter can also need more input before it
 * produces output. EOB seals the conversion segment and binds after its
 * filter tail. For a distinct rate-converted burst, first end any previous
 * segment with EOB or a successful local drain. A start marker alone
 * does not flush the previous filter tail.
 *
 * A muted write acknowledges and discards input for pacing. It cannot
 * start a burst. A muted PCM write carrying EOB can still end a burst
 * that started before mute.
 *
 * A local resampler drain fences unmuted writes from the time drain is
 * requested, even if it times out waiting for converter access. Retry
 * drain to completion before writing again, or close the stream.
 *
 * \return RIG_OK on partial or full progress, -RIG_EINVAL on bad arguments,
 *         flags other than SOB/EOB, a target beyond tx_schedule_horizon_ms,
 *         or a write during an unfinished local resampler drain,
 *         -RIG_ETIMEOUT when PCM admission or ring space times out
 *         (zero bytes accepted), -RIG_ENAVAIL for unsupported timed TX or a
 *         closing stream, -RIG_EIO for stream failure, or a backend error.
 */
extern HAMLIB_EXPORT(int)
rig_stream_write(RIG *rig,
                 rig_stream_t *stream,
                 const void *buffer,
                 size_t buffer_size,
                 size_t *bytes_written,
                 int timeout_ms,
                 const struct rig_stream_write_info *info);

/*!
 * \brief Wait for buffered TX data and any backend-owned frame to drain.
 *
 * A finishing local PCM drain waits for an active write within the same
 * timeout budget. It then settles any short final write at the accepted
 * boundary. A local resampler drain fences new unmuted writes even when
 * \a timeout_ms is zero. Hamlib submits the filter tail to the native TX
 * ring before waiting for the ring or backend to drain.
 * After a timeout, retry drain or close the stream. A write after a
 * successful drain starts a fresh segment. For burst callers, setting
 * RIG_STREAM_TIME_FLAG_EOB on the final write (or a zero-length PCM write)
 * also finishes the segment in sample order, including over netrigctl UDP.
 *
 * For local resampler and default ring drains, a positive timeout bounds
 * the wait in milliseconds, zero polls, and a negative value waits
 * indefinitely. With netrigctl, \a timeout_ms bounds the client wait (zero
 * polls and a negative value falls back to the port timeout), while the
 * daemon still applies its own backend flush timeout and keeps the segment
 * open for incoming UDP audio. Completion need not include radio playout.
 *
 * \return RIG_OK when drained, -RIG_ETIMEOUT if still pending, -RIG_ENAVAIL
 *         when closing, -RIG_EIO on a failed stream, or -RIG_EINVAL on bad args.
 */
extern HAMLIB_EXPORT(int)
rig_stream_drain(RIG *rig,
                 rig_stream_t *stream,
                 int timeout_ms);

/*!
 * \brief Read the accumulated counters of \a stream into \a stats.
 *
 * \a stats is zeroed first, so counters the stream does not track read as 0.
 * The values are cumulative since the stream was opened and cover local ring
 * overruns and underruns, gaps with their attributed sample counts, and the
 * remote-side counters reported over a network transport.
 *
 * \return RIG_OK, or -RIG_EINVAL on bad args or an unknown stream.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_stats(RIG *rig,
                     rig_stream_t *stream,
                     struct rig_stream_stats *stats);

/*!
 * \brief Fetch the next write-status event on a TX stream.
 *
 * \a timeout_ms < 0 blocks until an event arrives or the stream closes; 0 is
 * a non-blocking poll / drain; > 0 bounds the wait. A successful call consumes
 * the event and fills \a status, which the caller SHOULD zero-initialise.
 *
 * \return RIG_OK on an event, -RIG_ETIMEOUT if none arrived in time,
 *         -RIG_ENAVAIL if the stream is closing or is not a TX stream,
 *         -RIG_EINVAL on bad args.
 */
extern HAMLIB_EXPORT(int)
rig_stream_wait_write_status(RIG *rig,
                             rig_stream_t *stream,
                             struct rig_stream_write_status *status,
                             int timeout_ms);

/* Convention: getters that read only state cached on the opaque stream handle
 * take rig_stream_t* alone; any call that reaches the backend or rig-wide state
 * takes RIG* (e.g. rig_stream_get_hardware_time queries the device clock). */
/*!
 * \brief Most recent time anchor recorded for \a stream.
 *
 * An anchor ties a sample index to an instant, which is what lets a caller map
 * stream positions onto time.
 *
 * \return RIG_OK, -RIG_ENAVAIL if no anchor has been recorded yet, or
 *         -RIG_EINVAL on bad args.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_time_anchor(rig_stream_t *stream,
                           struct rig_stream_time_anchor *anchor);

/*!
 * \brief Samples written to \a stream since it was opened.
 *
 * Samples dropped by the pacing logic count too, so the value tracks stream
 * position rather than how much data is currently buffered.
 *
 * \return the sample count, or 0 if \a stream is NULL.
 */
extern HAMLIB_EXPORT(uint64_t)
rig_stream_get_samples_written(const rig_stream_t *stream);

/*!
 * \brief Current device time for \a stream.
 *
 * A backend that exposes a sample clock answers from the hardware. Otherwise
 * \a now is filled from the host clock and marked RIG_STREAM_TIME_SRC_HOST,
 * which is not tied to the radio's sample clock.
 *
 * \return RIG_OK, -RIG_EINVAL on bad args or an unknown stream, or a backend
 *         error.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_hardware_time(RIG *rig,
                             rig_stream_t *stream,
                             struct rig_stream_time_anchor *now);

/*!
 * \brief Direction and payload kind of \a stream.
 * \return the RIG_STREAM_TYPE_* value, or RIG_STREAM_TYPE_COUNT if \a stream
 *         is NULL.
 */
extern HAMLIB_EXPORT(rig_stream_type_t)
rig_stream_get_type(const rig_stream_t *stream);

/*!
 * \brief Identifier assigned to \a stream when it was opened.
 * \return the stream ID, or -1 if \a stream is NULL.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_id(const rig_stream_t *stream);

/*!
 * \brief Effective, frame-aligned sample payload budget (bytes) for a stream.
 *
 * Reports the per-datagram sample payload the sender will use, after the
 * configured \c mtu is clamped to the supported range and rounded down to a
 * whole frame. A TX client uses this to size its own packetization to match;
 * a value derived from a raised MTU indicates jumbo datagrams are in use.
 *
 * \return the payload budget in bytes, or -1 if \a stream is NULL.
 */
extern HAMLIB_EXPORT(int)
rig_stream_get_max_payload(const rig_stream_t *stream);

/*! \brief Pause device I/O: a paused RX stream withholds data (reads time out);
 *  the ring is left intact. The frontend flag is set only if the backend hook
 *  (when present) succeeds. \return RIG_OK or a negative error. */
extern HAMLIB_EXPORT(int)
rig_stream_pause(RIG *rig, rig_stream_t *stream);

/*! \brief Resume a paused stream (see rig_stream_pause()).
 *  \return RIG_OK or a negative error. */
extern HAMLIB_EXPORT(int)
rig_stream_resume(RIG *rig, rig_stream_t *stream);

/*! \brief Mute: RX reads return silence and TX writes are discarded, while the
 *  stream keeps running for pacing. \return RIG_OK or -RIG_EINVAL. */
extern HAMLIB_EXPORT(int)
rig_stream_mute(RIG *rig, rig_stream_t *stream);

/*! \brief Unmute a muted stream (see rig_stream_mute()).
 *  \return RIG_OK or -RIG_EINVAL. */
extern HAMLIB_EXPORT(int)
rig_stream_unmute(RIG *rig, rig_stream_t *stream);

/*! \brief Copy the most recent RX metadata (frequency/PTT/center) into
 *  \a meta. \return RIG_OK or a negative error. */
extern HAMLIB_EXPORT(int)
rig_stream_read_metadata(RIG *rig, rig_stream_t *stream,
                               struct rig_stream_metadata *meta);

/*! \brief Apply metadata to a TX stream (retune/PTT via the backend or the
 *  default set_freq/set_vfo/PTT path); duplicate fields are suppressed.
 *  \return RIG_OK or a negative error. */
extern HAMLIB_EXPORT(int)
rig_stream_write_metadata(RIG *rig, rig_stream_t *stream,
                          const struct rig_stream_metadata *meta);

extern HAMLIB_EXPORT(int)
rig_set_twiddle(RIG *rig,
                int seconds);

extern HAMLIB_EXPORT(int)
rig_get_twiddle(RIG *rig,
                int *seconds);

extern HAMLIB_EXPORT(int)
rig_set_uplink(RIG *rig,
               int val);

extern HAMLIB_EXPORT(const char *)
rig_get_info(RIG *rig);

extern HAMLIB_EXPORT(struct rig_caps *)
rig_get_caps(rig_model_t rig_model);

extern HAMLIB_EXPORT(const freq_range_t *)
rig_get_range(const freq_range_t *range_list,
              freq_t freq,
              rmode_t mode);

extern HAMLIB_EXPORT(pbwidth_t)
rig_passband_normal(RIG *rig,
                    rmode_t mode);
extern HAMLIB_EXPORT(pbwidth_t)
rig_passband_narrow(RIG *rig,
                    rmode_t mode);
extern HAMLIB_EXPORT(pbwidth_t)
rig_passband_wide(RIG *rig,
                  rmode_t mode);

extern HAMLIB_EXPORT(const char *)
rigerror(int errnum);
extern HAMLIB_EXPORT(const char *)
rigerror2(int errnum);

extern HAMLIB_EXPORT(int)
rig_setting2idx(setting_t s);

#define HAMLIB_SETTINGS_FILE "hamlib_settings"

extern HAMLIB_EXPORT(setting_t)
rig_idx2setting(int i);
/*
 * Even if these functions are prefixed with "rig_", they are not rig specific
 * Maybe "hamlib_" would have been better. Let me know. --SF
 */
extern HAMLIB_EXPORT(void)
rig_set_debug(enum rig_debug_level_e debug_level);

extern HAMLIB_EXPORT(void)
rig_get_debug(enum rig_debug_level_e *debug_level);

extern HAMLIB_EXPORT(void)
rig_set_debug_time_stamp(int flag);

#define rig_set_debug_level(level) rig_set_debug(level)

extern HAMLIB_EXPORT(int)
rig_need_debug(enum rig_debug_level_e debug_level);

#if defined(__MINGW_PRINTF_FORMAT)
#define HAMLIB_ATTRIBUTE_FORMAT_PRINTF \
    __attribute__((__format__(__MINGW_PRINTF_FORMAT, 2, 3)))
#elif defined(__GNUC__) || defined(__clang__)
#define HAMLIB_ATTRIBUTE_FORMAT_PRINTF \
    __attribute__((__format__(__printf__, 2, 3)))
#else
#define HAMLIB_ATTRIBUTE_FORMAT_PRINTF
#endif

extern HAMLIB_EXPORT(void)
rig_debug(enum rig_debug_level_e debug_level,
          const char *fmt, ...) HAMLIB_ATTRIBUTE_FORMAT_PRINTF;


extern HAMLIB_EXPORT(void)add2debugmsgsave(const char *s);
// this needs to be fairly big to avoid compiler warnings
extern HAMLIB_EXPORT_VAR(char) debugmsgsave[DEBUGMSGSAVE_SIZE];  // last debug msg
extern HAMLIB_EXPORT_VAR(char) debugmsgsave2[DEBUGMSGSAVE_SIZE];  // last-1 debug msg
// debugmsgsave3 is deprecated
extern HAMLIB_EXPORT_VAR(char) debugmsgsave3[DEBUGMSGSAVE_SIZE];  // last-2 debug msg
#define rig_debug_clear() { debugmsgsave[0] = debugmsgsave2[0] = debugmsgsave3[0] = 0; };

// Measuring elapsed time -- local variable inside function when macro is used
#define ELAPSED1 struct timespec __begin; elapsed_ms(&__begin, HAMLIB_ELAPSED_SET);
#define ELAPSED2 { int __hl_depth = HAMLIB_DEPTH_LOAD(rig); rig_debug(RIG_DEBUG_VERBOSE, "%s%d:%s: elapsed=%.0lfms\n", hl_stars(__hl_depth), __hl_depth, __func__, elapsed_ms(&__begin, HAMLIB_ELAPSED_GET)); }

// use this instead of snprintf for automatic detection of buffer limit
#define SNPRINTF(s,n,...) { if (snprintf(s,n,##__VA_ARGS__) >= (n)) fprintf(stderr,"***** %s(%d): message truncated *****\n", __func__, __LINE__); }

extern HAMLIB_EXPORT(vprintf_cb_t)
rig_set_debug_callback(vprintf_cb_t cb,
                       rig_ptr_t arg);

extern HAMLIB_EXPORT(FILE *)
rig_set_debug_file(FILE *stream);

/**
 * \brief Register caller-owned capabilities under a unique model ID.
 * \param caps Capabilities whose object and referenced storage must remain valid
 * while registered and until all RIG handles using them have been cleaned up;
 * keep the model ID unchanged while registered.
 * \return RIG_OK on success, -RIG_EINVAL for NULL or an already registered model
 * ID (including the same capabilities pointer), or -RIG_ENOMEM on allocation
 * failure. A failed registration leaves existing registrations unchanged.
 */
extern HAMLIB_EXPORT(int)
rig_register(struct rig_caps *caps);

/**
 * \brief Remove a model registration without freeing its capabilities.
 * \param rig_model Model ID to unregister.
 * \return RIG_OK on success, or -RIG_EINVAL if the model is not registered.
 * \note Existing RIG handles retain their capabilities pointers.
 */
extern HAMLIB_EXPORT(int)
rig_unregister(rig_model_t rig_model);

/**
 * \brief Enumerate registered capabilities until the callback returns zero.
 * \note A callback may unregister a model. Models removed before their turn
 * are skipped while absent.
 * \return RIG_OK, -RIG_EINVAL for a NULL callback, or -RIG_ENOMEM if a
 * collision bucket could not be copied for enumeration.
 */
extern HAMLIB_EXPORT(int)
rig_list_foreach(int (*cfunc)(const struct rig_caps *, rig_ptr_t),
                 rig_ptr_t data);

/**
 * \brief Enumerate registered model IDs with the rules of rig_list_foreach().
 */
extern HAMLIB_EXPORT(int)
rig_list_foreach_model(int (*cfunc)(const rig_model_t rig_model, rig_ptr_t),
                       rig_ptr_t data);

extern HAMLIB_EXPORT(int)
rig_load_backend(const char *be_name);

extern HAMLIB_EXPORT(int)
rig_check_backend(rig_model_t rig_model);

extern HAMLIB_EXPORT(int)
rig_load_all_backends(void);

typedef int (*rig_probe_func_t)(const hamlib_port_t *, rig_model_t, rig_ptr_t);

extern HAMLIB_EXPORT(int)
rig_probe_all(hamlib_port_t *p,
              rig_probe_func_t,
              rig_ptr_t);

extern HAMLIB_EXPORT(rig_model_t)
rig_probe(hamlib_port_t *p);


/* Misc calls */
extern HAMLIB_EXPORT(const char *) rig_strrmode(rmode_t mode);
extern HAMLIB_EXPORT(int)          rig_strrmodes(rmode_t modes, char *buf, int buflen);
extern HAMLIB_EXPORT(const char *) rig_strvfo(vfo_t vfo);
extern HAMLIB_EXPORT(const char *) rig_strfunc(setting_t);
extern HAMLIB_EXPORT(const char *) rig_strlevel(setting_t);
extern HAMLIB_EXPORT(const char *) rig_strparm(setting_t);
extern HAMLIB_EXPORT(const char *) rig_stragclevel(enum agc_level_e level);
extern HAMLIB_EXPORT(enum agc_level_e)  rig_levelagcstr (const char *agcString);
extern HAMLIB_EXPORT(enum agc_level_e)  rig_levelagcvalue (int agcValue);
extern HAMLIB_EXPORT(value_t) rig_valueagclevel (enum agc_level_e agcLevel);
extern HAMLIB_EXPORT(const char *) rig_strptrshift(rptr_shift_t);
extern HAMLIB_EXPORT(const char *) rig_strvfop(vfo_op_t op);
extern HAMLIB_EXPORT(const char *) rig_strscan(scan_t scan);
extern HAMLIB_EXPORT(const char *) rig_strstatus(enum rig_status_e status);
extern HAMLIB_EXPORT(const char *) rig_strmtype(chan_type_t mtype);
extern HAMLIB_EXPORT(const char *) rig_strspectrummode(enum rig_spectrum_mode_e mode);
extern HAMLIB_EXPORT(const char *) rig_strcommstatus(rig_comm_status_t vfo);
extern HAMLIB_EXPORT(const char *) rig_strcommreason(rig_comm_reason_t reason);

extern HAMLIB_EXPORT(rmode_t) rig_parse_mode(const char *s);
extern HAMLIB_EXPORT(vfo_t) rig_parse_vfo(const char *s);
extern HAMLIB_EXPORT(setting_t) rig_parse_func(const char *s);
extern HAMLIB_EXPORT(setting_t) rig_parse_level(const char *s);
extern HAMLIB_EXPORT(setting_t) rig_parse_parm(const char *s);
extern HAMLIB_EXPORT(vfo_op_t) rig_parse_vfo_op(const char *s);
extern HAMLIB_EXPORT(scan_t) rig_parse_scan(const char *s);
extern HAMLIB_EXPORT(rptr_shift_t) rig_parse_rptr_shift(const char *s);
extern HAMLIB_EXPORT(chan_type_t) rig_parse_mtype(const char *s);

extern HAMLIB_EXPORT(const char *) rig_license(void);
extern HAMLIB_EXPORT(const char *) rig_version(void);
extern HAMLIB_EXPORT(const char *) rig_copyright(void);

extern HAMLIB_EXPORT(void) rig_no_restore_ai(void);

extern HAMLIB_EXPORT(int) rig_get_cache_timeout_ms(RIG *rig, hamlib_cache_t selection);
extern HAMLIB_EXPORT(int) rig_set_cache_timeout_ms(RIG *rig, hamlib_cache_t selection, int ms);

extern HAMLIB_EXPORT(int) rig_set_vfo_opt(RIG *rig, int status);
extern HAMLIB_EXPORT(int) rig_get_vfo_info(RIG *rig, vfo_t vfo, freq_t *freq, rmode_t *mode, pbwidth_t *width, split_t *split, int *satmode);
extern HAMLIB_EXPORT(int) rig_get_rig_info(RIG *rig, char *response, int max_response_len);
extern HAMLIB_EXPORT(int) rig_get_cache(RIG *rig, vfo_t vfo, freq_t *freq, int * cache_ms_freq, rmode_t *mode, int *cache_ms_mode, pbwidth_t *width, int *cache_ms_width);
extern HAMLIB_EXPORT(int) rig_get_cache_freq(RIG *rig, vfo_t vfo, freq_t *freq, int * cache_ms_freq);

extern HAMLIB_EXPORT(int) rig_set_clock(RIG *rig, int year, int month, int day, int hour, int min, int sec, double msec, int utc_offset);
extern HAMLIB_EXPORT(int) rig_get_clock(RIG *rig, int *year, int *month, int *day, int *hour, int *min, int *sec, double *msec, int *utc_offset);

extern HAMLIB_EXPORT(int) rig_get_position(RIG *rig, struct rig_position *pos);
extern HAMLIB_EXPORT(int) rig_get_time(RIG *rig, struct rig_time *t);

typedef unsigned long rig_useconds_t;
extern HAMLIB_EXPORT(int) hl_usleep(rig_useconds_t msec);

extern HAMLIB_EXPORT(int) rig_cookie(RIG *rig, enum cookie_e cookie_cmd, char *cookie, int cookie_len);

extern HAMLIB_EXPORT(int) rig_password(RIG *rig, const char *key1);
extern HAMLIB_EXPORT(void) rig_password_generate_secret(const char *pass,
        char result[HAMLIB_SECRET_LENGTH + 1]);
extern HAMLIB_EXPORT(int) rig_send_raw(RIG *rig, const unsigned char* send, int send_len, unsigned char* reply, int reply_len, unsigned char *term);

extern HAMLIB_EXPORT(int)
longlat2locator(double longitude,
                double latitude,
                char *locator_res,
                int pair_count);

extern HAMLIB_EXPORT(int)
locator2longlat(double *longitude,
                double *latitude,
                const char *locator);

extern HAMLIB_EXPORT(char*) rig_make_md5(const char *pass);

extern HAMLIB_EXPORT(int) rig_set_lock_mode(RIG *rig, int lock);
extern HAMLIB_EXPORT(int) rig_get_lock_mode(RIG *rig, int *lock);

extern HAMLIB_EXPORT(int) rig_is_model(RIG *rig, rig_model_t model);

extern HAMLIB_EXPORT(char*) rig_date_strget(char *buf, int buflen, int localtime);

enum GPIO { GPIO1, GPIO2, GPIO3, GPIO4 };
extern HAMLIB_EXPORT(int) rig_cm108_get_bit(hamlib_port_t *p, enum GPIO gpio, int *bit);
extern HAMLIB_EXPORT(int) rig_cm108_set_bit(hamlib_port_t *p, enum GPIO gpio, int bit);
extern HAMLIB_EXPORT(int) rig_band_changed(RIG *rig, hamlib_bandselect_t band);

extern HAMLIB_EXPORT(void *) rig_data_pointer(RIG *rig, rig_ptrx_t idx);

//! @endcond

__END_DECLS

#endif /* _RIG_H */

/*! @} */
