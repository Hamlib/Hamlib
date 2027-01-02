/*
 * testdnssdannounce.c - unit test of the DNS-SD announcement module
 *
 * Copyright (c) 2026 by Sardar Azari AC8L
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

#include <stdio.h>
#include <string.h>

#include <sys/types.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <unistd.h>
#endif

#include "dnssd_announce.h"

/* the longest TXT entry and a terminating zero */
#define TXT_TEXT_SIZE 256

static int failures;

static int fake_starts;
static int fake_stops;
static int fake_refuses;
static int fake_token;
static void *fake_stopped_handle;
static struct dnssd_announce_service fake_service;

static void check(int condition, const char *message)
{
    if (!condition)
    {
        fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

static int fake_start(const struct dnssd_announce_service *service,
                      void **handle, char *message, size_t message_size)
{
    ++fake_starts;
    fake_service = *service;

    if (fake_refuses)
    {
        snprintf(message, message_size, "the fake responder says no");
        return -1;
    }

    *handle = &fake_token;
    return 0;
}

static void fake_stop(void *handle)
{
    ++fake_stops;
    fake_stopped_handle = handle;
}

static const struct dnssd_announce_backend fake_backend =
{
    "fake",
    fake_start,
    fake_stop
};

static void close_socket(int sock)
{
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

static struct sockaddr_in ipv4(unsigned a, unsigned b, unsigned c, unsigned d)
{
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(((unsigned long) a << 24) | (b << 16)
                                 | (c << 8) | d);
    return addr;
}

/* An IPv6 address from its first two and its last five bytes. */
static struct sockaddr_in6 ipv6(unsigned first, unsigned second,
                                const unsigned char tail[5])
{
    struct sockaddr_in6 addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_addr.s6_addr[0] = first;
    addr.sin6_addr.s6_addr[1] = second;
    memcpy(&addr.sin6_addr.s6_addr[11], tail, 5);
    return addr;
}

/* A TCP socket bound to the address; its port is stored in *port. */
static int bound_socket(const struct sockaddr *addr, socklen_t len,
                        unsigned short *port)
{
    struct sockaddr_storage bound;
    socklen_t bound_len = sizeof(bound);
    int sock = socket(addr->sa_family, SOCK_STREAM, 0);

    if (sock < 0)
    {
        return -1;
    }

    if (bind(sock, addr, len) != 0
            || getsockname(sock, (struct sockaddr *) &bound, &bound_len) != 0)
    {
        close_socket(sock);
        return -1;
    }

    if (port)
    {
        *port = ntohs(addr->sa_family == AF_INET
                      ? ((struct sockaddr_in *) &bound)->sin_port
                      : ((struct sockaddr_in6 *) &bound)->sin6_port);
    }

    return sock;
}

static int utf8_is_valid(const char *s)
{
    while (*s)
    {
        unsigned char c = (unsigned char) * s++;
        int more = 0;

        if ((c & 0xe0) == 0xc0)
        {
            more = 1;
        }
        else if ((c & 0xf0) == 0xe0)
        {
            more = 2;
        }
        else if (c >= 0x80)
        {
            return 0;
        }

        while (more--)
        {
            if (((unsigned char) * s++ & 0xc0) != 0x80)
            {
                return 0;
            }
        }
    }

    return 1;
}

static int ends_with(const char *s, const char *end)
{
    size_t len = strlen(s);
    size_t end_len = strlen(end);

    return len >= end_len && strcmp(s + len - end_len, end) == 0;
}

static void check_name(const char *mfg, const char *model, const char *host,
                       const char *expected)
{
    char name[DNSSD_ANNOUNCE_NAME_MAX + 1] = "";

    check(dnssd_announce_default_name(name, sizeof(name), mfg, model, host) == 0
          && strcmp(name, expected) == 0, expected);
}

static void test_default_name(void)
{
    char name[DNSSD_ANNOUNCE_NAME_MAX + 1] = "";
    char model[81];
    char host[61];
    char expected[DNSSD_ANNOUNCE_NAME_MAX + 1];
    int i;

    check_name("Hamlib", "Dummy", "shack-pi.local", "Hamlib Dummy (shack-pi)");
    check_name("QRP Labs", "QMX", "shack-pi", "QRP Labs QMX (shack-pi)");
    check_name("", "QMX", "shack-pi", "QMX (shack-pi)");
    check_name(NULL, "QMX", "shack-pi", "QMX (shack-pi)");
    check_name("QRP Labs", "QMX", "", "QRP Labs QMX");
    check_name("QRP Labs", "QMX", NULL, "QRP Labs QMX");

    memset(model, 'A', 80);
    model[80] = '\0';
    check(dnssd_announce_default_name(name, sizeof(name), "Hamlib", model,
                                      "pi") == 0, "long name refused");
    check(strlen(name) == 63, "long name is not 63 bytes");
    check(ends_with(name, " (pi)"), "long name lost its host");

    for (i = 0; i < 40; i++)
    {
        memcpy(model + 2 * i, "\xc3\xa9", 2);
    }

    /* "Xy " puts the 58 byte limit in the middle of a character */
    check(dnssd_announce_default_name(name, sizeof(name), "Xy", model,
                                      "pi") == 0, "UTF-8 name refused");
    check(strlen(name) == 62, "UTF-8 name is not cut at a character");
    check(utf8_is_valid(name), "UTF-8 name is not valid");
    check(ends_with(name, " (pi)"), "UTF-8 name lost its host");

    /* a host part that does not fit: the whole string is cut */
    memset(model, 'h', 80);
    check(dnssd_announce_default_name(name, sizeof(name), "Hamlib", "Dummy",
                                      model) == 0, "long host refused");
    check(strlen(name) == 63 && strncmp(name, "Hamlib Dummy (hhh", 17) == 0,
          "long host is not cut at 63 bytes");

    /* a cut after a space: one space before the host, not two */
    memset(model, 'A', 80);
    model[57] = ' ';
    check(dnssd_announce_default_name(name, sizeof(name), "", model,
                                      "pi") == 0, "name with a space refused");
    check(strlen(name) == 62 && strncmp(name, model, 57) == 0
          && strcmp(name + 57, " (pi)") == 0, "name cut after a space");

    /* a host of 60 bytes leaves no room for the radio */
    memset(host, 'h', 60);
    host[60] = '\0';
    snprintf(expected, sizeof(expected), "(%s)", host);
    check_name("Hamlib", "Dummy", host, expected);

    /* a host of 59 bytes leaves one byte, too little for the character */
    host[59] = '\0';
    snprintf(expected, sizeof(expected), "(%s)", host);
    check_name("", "\xc3\xa9", host, expected);

    check(dnssd_announce_default_name(NULL, 64, "a", "b", "c") == -1,
          "NULL name buffer");
    check(dnssd_announce_default_name(name, 63, "a", "b", "c") == -1,
          "name buffer of 63 bytes");
    check(dnssd_announce_default_name(name, sizeof(name), "", "", "c") == -1,
          "empty radio name");
    check(dnssd_announce_default_name(name, sizeof(name), NULL, NULL,
                                      "c") == -1, "NULL radio name");
}

static void check_protocol(const char *version, const char *expected)
{
    char value[32] = "";

    check(dnssd_announce_protocol(value, sizeof(value), version) == 0
          && strcmp(value, expected) == 0, version);
}

static void test_protocol(void)
{
    char value[32];
    char small[5];

    check_protocol("5.0.0~git", "hamlib,5.0");
    check_protocol("4.7.1", "hamlib,4.7");
    check_protocol("5", "hamlib,5.0");
    check(dnssd_announce_protocol(value, sizeof(value), NULL) == -1,
          "NULL version");
    check(dnssd_announce_protocol(value, sizeof(value), "") == -1,
          "empty version");
    check(dnssd_announce_protocol(value, sizeof(value), "git") == -1,
          "version without digits");
    check(dnssd_announce_protocol(small, sizeof(small), "5.0") == -1,
          "small protocol buffer");
}

static void test_txt(void)
{
    unsigned char txt[DNSSD_ANNOUNCE_TXT_MAX];
    unsigned char before[DNSSD_ANNOUNCE_TXT_MAX];
    char value[301];
    size_t len = 0;
    size_t old_len;

    memset(txt, 0, sizeof(txt));
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "txtvers", "1") == 0,
          "first TXT entry refused");
    check(len == 10 && memcmp(txt, "\x09txtvers=1", 10) == 0,
          "first TXT entry differs");
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "a", "b") == 0
          && len == 14 && memcmp(txt, "\x09txtvers=1\x03" "a=b", 14) == 0,
          "second TXT entry is not appended");

    memset(value, 'v', 300);
    value[300] = '\0';
    old_len = len;
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "k", value) == 0
          && txt[old_len] == 255 && len == old_len + 256,
          "long TXT value is not cut to 255");

    /* 253 bytes are left for the value: the last character must not split */
    memcpy(value + 252, "\xc3\xa9", 2);
    len = 0;
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "k", value) == 0
          && txt[0] == 254 && len == 255,
          "long TXT value splits a character");

    len = 14;
    memcpy(before, txt, sizeof(txt));
    check(dnssd_announce_txt_add(txt, 17, &len, "c", "d") == -1,
          "TXT entry that does not fit");
    check(len == 14 && memcmp(before, txt, sizeof(txt)) == 0,
          "refused TXT entry changed the record");
    check(dnssd_announce_txt_add(txt, 18, &len, "c", "d") == 0 && len == 18,
          "TXT entry that just fits");

    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, NULL, "1") == -1,
          "NULL TXT key");
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "", "1") == -1,
          "empty TXT key");
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "a=b", "1") == -1,
          "TXT key with =");
    len = 0;
    check(dnssd_announce_txt_add(txt, sizeof(txt), &len, "key", NULL) == 0
          && len == 5 && memcmp(txt, "\x04key=", 5) == 0, "NULL TXT value");
}

/* The next entry of the record is this key and value. */
static void check_next(const unsigned char *txt, size_t len, size_t *pos,
                       const char *key, const char *value)
{
    char got_key[TXT_TEXT_SIZE] = "";
    char got_value[TXT_TEXT_SIZE] = "";

    check(dnssd_announce_txt_next(txt, len, pos, got_key, sizeof(got_key),
                                  got_value, sizeof(got_value)) == 1
          && strcmp(got_key, key) == 0 && strcmp(got_value, value) == 0, key);
}

static void test_txt_next(void)
{
    static const unsigned char plain[] = "\x04" "flag" "\x05" "a=b=c";
    static const unsigned char overrun[] = "\x03" "a=b" "\x05" "c=d";
    unsigned char txt[DNSSD_ANNOUNCE_TXT_MAX];
    char key[TXT_TEXT_SIZE];
    char value[TXT_TEXT_SIZE];
    size_t len = 0;
    size_t pos = 0;

    dnssd_announce_txt_add(txt, sizeof(txt), &len, "txtvers", "1");
    dnssd_announce_txt_add(txt, sizeof(txt), &len, "protocol", "hamlib,5.0");
    dnssd_announce_txt_add(txt, sizeof(txt), &len, "streams", "NONE");
    check_next(txt, len, &pos, "txtvers", "1");
    check_next(txt, len, &pos, "protocol", "hamlib,5.0");
    check_next(txt, len, &pos, "streams", "NONE");
    check(dnssd_announce_txt_next(txt, len, &pos, key, sizeof(key), value,
                                  sizeof(value)) == 0 && pos == len,
          "end of the TXT record");

    pos = 0;
    check(dnssd_announce_txt_next(txt, len, &pos, key, 2, value,
                                  sizeof(value)) == -1 && pos == 0,
          "small TXT key buffer");
    check(dnssd_announce_txt_next(txt, len, &pos, key, 7, value,
                                  sizeof(value)) == -1,
          "TXT key buffer without room for the end");
    check(dnssd_announce_txt_next(txt, len, &pos, key, 8, value, 1) == -1,
          "small TXT value buffer");
    check(dnssd_announce_txt_next(txt, len, &pos, key, 8, value, 2) == 1,
          "TXT buffers that just fit");

    /* without the terminating zero of the string */
    len = sizeof(plain) - 1;
    pos = 0;
    check_next(plain, len, &pos, "flag", "");
    check_next(plain, len, &pos, "a", "b=c");

    len = sizeof(overrun) - 1;
    pos = 0;
    check_next(overrun, len, &pos, "a", "b");
    check(dnssd_announce_txt_next(overrun, len, &pos, key, sizeof(key), value,
                                  sizeof(value)) == -1,
          "TXT entry past the end of the record");
}

static void check_loopback4(struct sockaddr_in addr, int expected,
                            const char *message)
{
    check(dnssd_announce_addr_is_loopback((struct sockaddr *) &addr)
          == expected, message);
}

static void check_loopback6(struct sockaddr_in6 addr, int expected,
                            const char *message)
{
    check(dnssd_announce_addr_is_loopback((struct sockaddr *) &addr)
          == expected, message);
}

static struct sockaddr_in6 ipv4_mapped(unsigned a, unsigned b, unsigned c,
                                       unsigned d)
{
    unsigned char tail[5];
    struct sockaddr_in6 addr;

    tail[0] = 0xff;
    tail[1] = a;
    tail[2] = b;
    tail[3] = c;
    tail[4] = d;
    addr = ipv6(0, 0, tail);
    addr.sin6_addr.s6_addr[10] = 0xff;
    return addr;
}

static void test_addresses(void)
{
    static const unsigned char zero[5] = { 0, 0, 0, 0, 0 };
    static const unsigned char one[5] = { 0, 0, 0, 0, 1 };
    struct sockaddr_in any4 = ipv4(0, 0, 0, 0);
    struct sockaddr_in6 any6 = ipv6(0, 0, zero);
    struct sockaddr_in6 scoped = ipv6(0xfe, 0x80, one);
    struct sockaddr_in6 global = ipv6(0x20, 0x01, one);

    /* 2001:db8::1 */
    global.sin6_addr.s6_addr[2] = 0x0d;
    global.sin6_addr.s6_addr[3] = 0xb8;

    check_loopback4(ipv4(127, 0, 0, 1), 1, "127.0.0.1 is loopback");
    check_loopback4(ipv4(127, 255, 0, 1), 1, "127.255.0.1 is loopback");
    check_loopback6(ipv6(0, 0, one), 1, "::1 is loopback");
    check_loopback6(ipv4_mapped(127, 0, 0, 1), 1,
                    "::ffff:127.0.0.1 is loopback");
    check_loopback4(any4, 0, "0.0.0.0 is not loopback");
    check_loopback4(ipv4(192, 0, 2, 5), 0, "192.0.2.5 is not loopback");
    check_loopback6(any6, 0, ":: is not loopback");
    check_loopback6(global, 0, "2001:db8::1 is not loopback");
    check_loopback6(ipv4_mapped(192, 0, 2, 5), 0,
                    "::ffff:192.0.2.5 is not loopback");
    check(dnssd_announce_addr_is_loopback(NULL) == 0, "NULL is not loopback");

    check(dnssd_announce_addr_ifindex((struct sockaddr *) &any4) == 0,
          "interface of 0.0.0.0");
    check(dnssd_announce_addr_ifindex((struct sockaddr *) &any6) == 0,
          "interface of ::");
    check(dnssd_announce_addr_ifindex(NULL) == 0, "interface of NULL");
#if defined(HAVE_GETIFADDRS) && defined(HAVE_IF_NAMETOINDEX) \
    && defined(HAVE_IFADDRS_H) && defined(HAVE_NET_IF_H)
    {
        struct sockaddr_in local = ipv4(127, 0, 0, 1);

        check(dnssd_announce_addr_ifindex((struct sockaddr *) &local) != 0,
              "interface of 127.0.0.1");
    }
#endif
    scoped.sin6_scope_id = 7;
    check(dnssd_announce_addr_ifindex((struct sockaddr *) &scoped) == 7,
          "interface of a scoped address");
}

/* Start with the fake backend and compare the status. */
static struct dnssd_announce *
start(const struct dnssd_announce_request *request,
      enum dnssd_announce_status expected, char *message, const char *what)
{
    /* not NULL, to see that it is set in every case; never dereferenced */
    struct dnssd_announce *const untouched =
        (struct dnssd_announce *) &fake_token;
    struct dnssd_announce *announce = untouched;

    memset(&fake_service, 0, sizeof(fake_service));
    message[0] = '\0';
    check(dnssd_announce_start(request, &announce, message,
                               DNSSD_ANNOUNCE_MSG_MAX) == expected, what);
    check(announce != untouched, what);
    check((announce != NULL) == (expected == DNSSD_ANNOUNCE_STARTED), what);
    return announce == untouched ? NULL : announce;
}

static void expected_txt(unsigned char *txt, size_t *len)
{
    static const char *const fixed[] = { "model=1", "rig=Hamlib Dummy" };
    char protocol[64];
    const char *entries[4];
    unsigned major = 0;
    unsigned minor = 0;
    int i;

    check(sscanf(PACKAGE_VERSION, "%u.%u", &major, &minor) >= 1,
          "package version");
    snprintf(protocol, sizeof(protocol), "protocol=hamlib,%u.%u", major, minor);
    entries[0] = "txtvers=1";
    entries[1] = protocol;
    entries[2] = fixed[0];
    entries[3] = fixed[1];
    *len = 0;

    for (i = 0; i < 4; i++)
    {
        size_t n = strlen(entries[i]);

        txt[(*len)++] = (unsigned char) n;
        memcpy(txt + *len, entries[i], n);
        *len += n;
    }
}

static int last_entry_begins(const struct dnssd_announce_service *service,
                             const char *prefix)
{
    size_t at = 0;
    size_t last = 0;

    while (at < service->txt_len)
    {
        last = at;
        at += 1 + service->txt[at];
    }

    return at == service->txt_len && at > 0
           && strncmp((const char *) service->txt + last + 1, prefix,
                      strlen(prefix)) == 0;
}

/* A given name that is not UTF-8 is refused before the backend sees it. */
static void check_refused_name(const struct dnssd_announce_request *request,
                               const char *name, const char *what)
{
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];
    int starts = fake_starts;

    changed.name = name;
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_FAILED, message, what));
    check(strcmp(message, "not announced, the name is not valid UTF-8") == 0,
          what);
    check(fake_starts == starts, what);
}

#ifdef _WIN32
/* On Windows a given name is in the ANSI code page. */
static void test_given_name_encoding(
    const struct dnssd_announce_request *request)
{
    static const WCHAR wide[] = L"K\u00fc" L"che";
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];
    char ansi[32] = "";
    WCHAR back[32] = L"";

    WideCharToMultiByte(CP_ACP, 0, wide, -1, ansi, sizeof(ansi), NULL, NULL);
    MultiByteToWideChar(CP_ACP, 0, ansi, -1, back, 32);

    if (wcscmp(wide, back) != 0)
    {
        printf("name in the ANSI code page skipped: code page %u has no "
               "u-umlaut\n", GetACP());
        return;
    }

    changed.name = ansi;
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "name in the ANSI code page"));
    check(strcmp(fake_service.name, "K\xc3\xbc" "che") == 0,
          "name in the ANSI code page differs");
}
#else
static void check_kept_name(const struct dnssd_announce_request *request,
                            const char *name, const char *what)
{
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];

    changed.name = name;
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              what));
    check(strcmp(fake_service.name, name) == 0, what);
}

static void test_given_name_encoding(
    const struct dnssd_announce_request *request)
{
    char long_name[71];

    check_refused_name(request, "K\xfc" "che", "Latin-1 name");
    check_refused_name(request, "abc\xc3", "name that ends in a character");
    check_refused_name(request, "abc\xe2\x82", "three byte character cut");
    check_refused_name(request, "\x80" "abc", "stray continuation byte");
    check_refused_name(request, "\xc0\xaf", "overlong two byte form");
    check_refused_name(request, "\xe0\x80\xaf", "overlong three byte form");
    check_refused_name(request, "\xf0\x80\x80\xaf", "overlong four byte form");
    check_refused_name(request, "\xed\xa0\x80", "surrogate");
    check_refused_name(request, "\xf4\x90\x80\x80", "above U+10FFFF");

    check_kept_name(request, "K\xc3\xbc" "che", "two byte character");
    check_kept_name(request, "\xe2\x82\xac \xed\x9f\xbf \xee\x80\x80",
                    "three byte characters");
    check_kept_name(request, "\xf0\x90\x80\x80 \xf4\x8f\xbf\xbf",
                    "four byte characters");

    /* the cut to 63 bytes must not hide the bad byte */
    memset(long_name, 'n', 70);
    long_name[69] = '\xfc';
    long_name[70] = '\0';
    check_refused_name(request, long_name, "bad byte after the cut");
}
#endif

/* Windows' functions take no dot in a name: there it becomes an underscore.
 * Everywhere else it stays. */
static void test_name_with_dot(const struct dnssd_announce_request *request)
{
#ifdef HAVE_DNSSD_WINDNS
    static const char given[] = "Kit_Dot_2 \\ back";
    static const char standard[] = "Hamlib Model 1_5 (shack-pi)";
#else
    static const char given[] = "Kit.Dot.2 \\ back";
    static const char standard[] = "Hamlib Model 1.5 (shack-pi)";
#endif
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];

    changed.name = "Kit.Dot.2 \\ back";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "given name with a dot"));
    check(strcmp(fake_service.name, given) == 0,
          "given name with a dot differs");
    check(strstr(message, given) != NULL, "message for a name with a dot");

    changed.name = NULL;
    changed.model_name = "Model 1.5";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "default name with a dot"));
    check(strcmp(fake_service.name, standard) == 0,
          "default name with a dot differs");
    check(last_entry_begins(&fake_service, "rig=Hamlib Model 1.5"),
          "dot in the TXT record");
}

static void test_name_encoding(const struct dnssd_announce_request *request)
{
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];

    test_given_name_encoding(request);

    /* the default name can only be bad through the host name */
    changed.host = "K\xfc" "che";
    check_refused_name(&changed, NULL, "Latin-1 host name");

    changed.host = "K\xc3\xbc" "che";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "UTF-8 host name"));
    check(strcmp(fake_service.name, "Hamlib Dummy (K\xc3\xbc" "che)") == 0,
          "UTF-8 host name differs");
}

/* Without a host in the request the name has the system's, whatever it is. */
static void test_system_host(const struct dnssd_announce_request *request)
{
    struct dnssd_announce_request changed = *request;
    struct dnssd_announce *announce = NULL;
    char message[DNSSD_ANNOUNCE_MSG_MAX] = "";
    char name[DNSSD_ANNOUNCE_NAME_MAX + 1] = "";
    char hostname[256] = "";

    if (gethostname(hostname, sizeof(hostname)) != 0)
    {
        hostname[0] = '\0';
    }

    hostname[sizeof(hostname) - 1] = '\0';
#ifdef _WIN32
    {
        const char *c;

        /* one that is not ASCII is converted from the ANSI code page */
        for (c = hostname; *c; c++)
        {
            if ((unsigned char) *c >= 0x80)
            {
                return;
            }
        }
    }
#endif
    check(dnssd_announce_default_name(name, sizeof(name), "Hamlib", "Dummy",
                                      hostname) == 0, "system's host refused");

    changed.host = NULL;

    if (dnssd_announce_start(&changed, &announce, message, sizeof(message))
            == DNSSD_ANNOUNCE_STARTED)
    {
        check(strcmp(fake_service.name, name) == 0,
              "name with the system's host");
    }
    else
    {
        /* the only reason there can be is a host name that is not UTF-8 */
        check(strcmp(message, "not announced, the name is not valid UTF-8")
              == 0, "host from the system");
    }

    dnssd_announce_stop(announce);
}

static void check_streams(const char *const *names, int count,
                          const char *expected)
{
    char value[64] = "";

    check(dnssd_announce_streams(value, sizeof(value), names, count) == 0
          && strcmp(value, expected) == 0, expected);
}

static void test_streams(void)
{
    static const char *const three[] = { "AUDIO_RX", "AUDIO_TX", "IQ_RX" };
    static const char *const twice[] = { "AUDIO_RX", "AUDIO_RX", "IQ_RX" };
    char value[64];
    char small[5];

    check_streams(three, 3, "AUDIO_RX,AUDIO_TX,IQ_RX");
    check_streams(twice, 3, "AUDIO_RX,IQ_RX");
    check_streams(three, 0, "NONE");
    check_streams(NULL, 0, "NONE");
    check(dnssd_announce_streams(small, sizeof(small), three, 1) == -1,
          "small streams buffer");
    check(dnssd_announce_streams(small, 4, NULL, 0) == -1,
          "streams buffer too small for NONE");
    check(dnssd_announce_streams(NULL, sizeof(value), three, 1) == -1,
          "NULL streams buffer");
    check(dnssd_announce_streams(value, sizeof(value), NULL, 1) == -1,
          "NULL stream names");
}

/* The TXT record is the four fixed entries followed by these, in order. */
static void check_txt_tail(const struct dnssd_announce_request *request,
                           const char *first, const char *second,
                           const char *what)
{
    const char *tail[2];
    unsigned char txt[DNSSD_ANNOUNCE_TXT_MAX];
    char message[DNSSD_ANNOUNCE_MSG_MAX];
    size_t len;
    int i;

    tail[0] = first;
    tail[1] = second;
    expected_txt(txt, &len);

    for (i = 0; i < 2 && tail[i]; i++)
    {
        size_t n = strlen(tail[i]);

        txt[len++] = (unsigned char) n;
        memcpy(txt + len, tail[i], n);
        len += n;
    }

    dnssd_announce_stop(start(request, DNSSD_ANNOUNCE_STARTED, message,
                              what));
    check(fake_service.txt_len == len
          && memcmp(fake_service.txt, txt, len) == 0, what);
}

static void check_refused_streams(const struct dnssd_announce_request *request,
                                  const char *streams, const char *what)
{
    struct dnssd_announce_request changed = *request;
    char message[DNSSD_ANNOUNCE_MSG_MAX];
    int starts = fake_starts;

    changed.streams = streams;
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_FAILED, message, what));
    check(strcmp(message, "not announced, the TXT record cannot be built")
          == 0, what);
    check(fake_starts == starts, what);
}

static void test_optional_txt(const struct dnssd_announce_request *request)
{
    struct dnssd_announce_request changed = *request;
    char value[249];
    char entry[256];
    char message[DNSSD_ANNOUNCE_MSG_MAX];

    check_txt_tail(&changed, NULL, NULL, "TXT without the optional keys");

    changed.streams = "AUDIO_RX,AUDIO_TX";
    changed.password = 1;
    check_txt_tail(&changed, "streams=AUDIO_RX,AUDIO_TX", "auth=password",
                   "TXT with streams and auth");

    changed.streams = "NONE";
    changed.password = 0;
    check_txt_tail(&changed, "streams=NONE", NULL, "TXT with streams=NONE");

    changed.streams = NULL;
    changed.password = 1;
    check_txt_tail(&changed, "auth=password", NULL, "TXT with auth alone");

    /* "streams=" leaves 247 bytes of a TXT entry for the value */
    memset(value, 's', sizeof(value));
    value[247] = '\0';
    snprintf(entry, sizeof(entry), "streams=%s", value);
    changed.streams = value;
    changed.password = 0;
    check_txt_tail(&changed, entry, NULL, "streams that fill a TXT entry");

    value[247] = 's';
    value[248] = '\0';
    check_refused_streams(request, value, "streams too long for a TXT entry");
    check_refused_streams(request, "AUDIO_RX\xfc", "streams not UTF-8");

    /* the entries before them leave no room in the record */
    changed = *request;
    changed.model_name = value;
    value[240] = '\0';
    changed.streams = value;
    changed.name = "Shack";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_FAILED, message,
                              "full TXT record"));
    check(strcmp(message, "not announced, the TXT record cannot be built")
          == 0, "full TXT record message");
}

static void test_start(void)
{
    const struct dnssd_announce_backend *previous;
    struct dnssd_announce_request request;
    struct dnssd_announce_request changed;
    struct dnssd_announce *announce;
    struct sockaddr_in local = ipv4(127, 0, 0, 1);
    struct sockaddr_in any = ipv4(0, 0, 0, 0);
    char message[DNSSD_ANNOUNCE_MSG_MAX];
    char expected[DNSSD_ANNOUNCE_MSG_MAX];
    char long_name[101];
    unsigned char txt[DNSSD_ANNOUNCE_TXT_MAX];
    size_t txt_len;
    unsigned short port = 0;
    int loop_sock;
    int sock;

    loop_sock = bound_socket((struct sockaddr *) &local, sizeof(local), NULL);
    sock = bound_socket((struct sockaddr *) &any, sizeof(any), &port);
    check(loop_sock >= 0 && sock >= 0, "cannot bind test sockets");

    memset(&request, 0, sizeof(request));
    request.type = DNSSD_ANNOUNCE_TYPE_RIGCTLD;
    request.device_key = "rig";
    request.mfg_name = "Hamlib";
    request.model_name = "Dummy";
    request.model = 1;
    request.host = "shack-pi.local";
    request.sock_listen = sock;

    previous = dnssd_announce_set_backend(NULL);

    start(&request, DNSSD_ANNOUNCE_UNAVAILABLE, message, "no backend");
    check(strcmp(message, "not available, this Hamlib was built without "
                 "DNS-SD (Bonjour, Avahi, Windows) support") == 0,
          "unavailable message");

    changed = request;
    changed.sock_listen = loop_sock;
    start(&changed, DNSSD_ANNOUNCE_UNAVAILABLE, message,
          "no backend wins over loopback");

    check(dnssd_announce_set_backend(&fake_backend) == NULL,
          "previous backend is not NULL");

    start(&changed, DNSSD_ANNOUNCE_LOOPBACK, message, "loopback socket");
    check(fake_starts == 0, "backend called for a loopback socket");
    check(strcmp(message, "not announced, the daemon listens on a loopback "
                 "address only") == 0, "loopback message");

    announce = start(&request, DNSSD_ANNOUNCE_STARTED, message, "start");
    check(fake_starts == 1, "backend not called once");
    check(fake_service.type
          && strcmp(fake_service.type, "_rigctld._tcp") == 0, "service type");
    check(strcmp(fake_service.name, "Hamlib Dummy (shack-pi)") == 0,
          "service name");
    check(port != 0 && fake_service.port == port, "service port");
    check(fake_service.ifindex == 0, "service interface");
    check(fake_service.family == AF_INET, "service family");
    expected_txt(txt, &txt_len);
    check(fake_service.txt_len == txt_len
          && memcmp(fake_service.txt, txt, txt_len) == 0, "service TXT record");
    snprintf(expected, sizeof(expected),
             "announcing \"Hamlib Dummy (shack-pi)\" as _rigctld._tcp "
             "on port %u", (unsigned) port);
    check(strcmp(message, expected) == 0, "started message");
    check(fake_stops == 0, "stopped too early");
    dnssd_announce_stop(announce);
    check(fake_stops == 1 && fake_stopped_handle == &fake_token,
          "backend not stopped with its handle");

    announce = NULL;
    check(dnssd_announce_start(&request, &announce, NULL, 0)
          == DNSSD_ANNOUNCE_STARTED, "start without a message buffer");
    dnssd_announce_stop(announce);

    changed = request;
    changed.name = "Shack radio";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "given name"));
    check(strcmp(fake_service.name, "Shack radio") == 0, "given name differs");

    memset(long_name, 'n', 100);
    long_name[100] = '\0';
    changed.name = long_name;
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "long given name"));
    check(strlen(fake_service.name) == 63
          && strncmp(fake_service.name, long_name, 63) == 0,
          "long given name is not cut");

    test_name_encoding(&request);

    test_name_with_dot(&request);

    test_system_host(&request);

    test_optional_txt(&request);

    changed = request;
    changed.type = DNSSD_ANNOUNCE_TYPE_ROTCTLD;
    changed.device_key = "rot";
    dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED, message,
                              "rotator"));
    check(last_entry_begins(&fake_service, "rot="), "rotator TXT key");

    fake_refuses = 1;
    fake_stops = 0;
    start(&request, DNSSD_ANNOUNCE_FAILED, message, "refusing backend");
    check(strcmp(message, "the fake responder says no") == 0,
          "backend message");
    check(fake_stops == 0, "stopped a backend that did not start");
    fake_refuses = 0;

    changed = request;
    changed.sock_listen = -1;
    start(&changed, DNSSD_ANNOUNCE_FAILED, message, "no socket");
    check(strcmp(message, "not announced, the listening socket has no address")
          == 0, "no socket message");
    changed = request;
    changed.type = NULL;
    start(&changed, DNSSD_ANNOUNCE_FAILED, message, "no type");
    check(strncmp(message, "not announced, ", 15) == 0, "no type message");

    fake_stops = 0;
    dnssd_announce_stop(NULL);
    check(fake_stops == 0, "stop of nothing");

    /* the IPv6 wildcard serves both families; skipped without IPv6 */
    {
        static const unsigned char zero[5] = { 0, 0, 0, 0, 0 };
        struct sockaddr_in6 any6 = ipv6(0, 0, zero);
        int sock6 = bound_socket((struct sockaddr *) &any6, sizeof(any6),
                                 NULL);

        if (sock6 >= 0)
        {
            changed = request;
            changed.sock_listen = sock6;
            dnssd_announce_stop(start(&changed, DNSSD_ANNOUNCE_STARTED,
                                      message, "IPv6 wildcard"));
            check(fake_service.family == AF_UNSPEC, "IPv6 wildcard family");
            close_socket(sock6);
        }
    }

    dnssd_announce_set_backend(previous);
    close_socket(loop_sock);
    close_socket(sock);
}

int main(void)
{
#ifdef _WIN32
    WSADATA wsadata;

    if (WSAStartup(MAKEWORD(2, 2), &wsadata) != 0)
    {
        fprintf(stderr, "FAIL: WSAStartup\n");
        return 1;
    }

#endif

    test_default_name();
    test_protocol();
    test_txt();
    test_txt_next();
    test_streams();
    test_addresses();
    test_start();

    return failures ? 1 : 0;
}
