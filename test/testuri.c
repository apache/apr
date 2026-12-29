/* Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <stdio.h>
#include <stdlib.h>

#include "testutil.h"
#include "apr_general.h"
#include "apr_strings.h"
#include "apr_uri.h"

struct aup_test {
    const char *uri;
    apr_status_t rv;
    const char *scheme;
    const char *hostinfo;
    const char *user;
    const char *password;
    const char *hostname;
    const char *port_str;
    const char *path;
    const char *query;
    const char *fragment;
    apr_port_t  port;
    const char *unparsed; /* apr_uri_unparse()'s result, if not uri */
};

struct aup_test aup_tests[] =
{
    { "http://[/::1]/index.html", APR_EGENERAL },
    { "http://[", APR_EGENERAL },
    { "http://[?::1]/index.html", APR_EGENERAL },

    {
        "http://127.0.0.1:9999/asdf.html",
        0, "http", "127.0.0.1:9999", NULL, NULL, "127.0.0.1", "9999", "/asdf.html", NULL, NULL, 9999
    },
    {
        "http://127.0.0.1:9999a/asdf.html",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://[::127.0.0.1]:9999/asdf.html",
        0, "http", "[::127.0.0.1]:9999", NULL, NULL, "::127.0.0.1", "9999", "/asdf.html", NULL, NULL, 9999
    },
    {
        "http://[::127.0.0.1]:9999a/asdf.html",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "/error/include/top.html",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "/error/include/top.html", NULL, NULL, 0
    },
    {
        "/error/include/../contact.html.var",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "/error/include/../contact.html.var", NULL, NULL, 0
    },
    {
        "/",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "/", NULL, NULL, 0
    },
    {
        "/manual/",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "/manual/", NULL, NULL, 0
    },
    {
        "/cocoon/developing/graphics/Using%20Databases-label_over.jpg",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "/cocoon/developing/graphics/Using%20Databases-label_over.jpg", NULL, NULL, 0
    },
    {
        "http://sonyamt:garbage@127.0.0.1/filespace/",
        0, "http", "sonyamt:garbage@127.0.0.1", "sonyamt", "garbage", "127.0.0.1", NULL, "/filespace/", NULL, NULL, 80
    },
    {
        "http://sonyamt:garbage@[fe80::1]/filespace/",
        0, "http", "sonyamt:garbage@[fe80::1]", "sonyamt", "garbage", "fe80::1", NULL, "/filespace/", NULL, NULL, 80
    },
    {
        "http://sonyamt@[fe80::1]/filespace/?arg1=store",
        0, "http", "sonyamt@[fe80::1]", "sonyamt", NULL, "fe80::1", NULL, "/filespace/", "arg1=store", NULL, 80
    },
    {
        /* https://datatracker.ietf.org/doc/html/rfc6874 */
        "http://[fe80::1%25iface]/",
        0, "http", "[fe80::1%25iface]", NULL, NULL, "fe80::1%iface", NULL, "/", NULL, NULL, 80
    },
    {
        /* https://datatracker.ietf.org/doc/html/rfc6874 */
        "http://[ffff::1%25iface]/",
        0, "http", "[ffff::1%25iface]", NULL, NULL, "ffff::1%25iface", NULL, "/", NULL, NULL, 80
    },
    {
        "https://example.com/",
        0, "https", "example.com", NULL, NULL, "example.com", NULL, "/", NULL, NULL, 443
    },
    {
        "http://example.com:/",
        0, "http", "example.com:", NULL, NULL, "example.com", "", "/", NULL, NULL, 80,
        "http://example.com/"
    },
    {
        "http://localhost",
        0, "http", "localhost", NULL, NULL, "localhost", NULL, NULL, NULL, NULL, 80
    },
    /* The port of a URI with an authority: the one given, else the scheme's
     * default (0 for an unknown scheme), on every path of apr_uri_parse(). */
    {
        "http://example.com?q=1",
        0, "http", "example.com", NULL, NULL, "example.com", NULL, NULL, "q=1", NULL, 80
    },
    {
        "http://example.com#frag",
        0, "http", "example.com", NULL, NULL, "example.com", NULL, NULL, NULL, "frag", 80
    },
    {
        "HTTP://Example.COM/",
        0, "HTTP", "Example.COM", NULL, NULL, "Example.COM", NULL, "/", NULL, NULL, 80
    },
    {
        "ftp://ftp.example.com/pub/",
        0, "ftp", "ftp.example.com", NULL, NULL, "ftp.example.com", NULL, "/pub/", NULL, NULL, 21
    },
    {
        "ssh://user@example.com/",
        0, "ssh", "user@example.com", "user", NULL, "example.com", NULL, "/", NULL, NULL, 22
    },
    {
        "http://user:pass@example.com:/",
        0, "http", "user:pass@example.com:", "user", "pass", "example.com", "", "/", NULL, NULL, 80,
        "http://user:pass@example.com/"
    },
    {
        "http://[::1]/",
        0, "http", "[::1]", NULL, NULL, "::1", NULL, "/", NULL, NULL, 80
    },
    {
        "http://[::1]:/",
        0, "http", "[::1]:", NULL, NULL, "::1", "", "/", NULL, NULL, 80,
        "http://[::1]/"
    },
    {
        "http://[::1]:8080/",
        0, "http", "[::1]:8080", NULL, NULL, "::1", "8080", "/", NULL, NULL, 8080
    },
    {
        "http://[::1]",
        0, "http", "[::1]", NULL, NULL, "::1", NULL, NULL, NULL, NULL, 80
    },
    {
        "http://[::1]?q=1",
        0, "http", "[::1]", NULL, NULL, "::1", NULL, NULL, "q=1", NULL, 80
    },
    {
        "http://[::1]#frag",
        0, "http", "[::1]", NULL, NULL, "::1", NULL, NULL, NULL, "frag", 80
    },
    {
        "http://user:pw@[::1]:80/",
        0, "http", "user:pw@[::1]:80", "user", "pw", "::1", "80", "/", NULL, NULL, 80,
        "http://user:pw@[::1]/"
    },
    /* Only a port can follow the ']' of an IPv6 address. */
    {
        "http://[::1]8080/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://[::1]example.com/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://[::1]example.com:80/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://[::1]]/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://user@[::1]8080/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:0/",
        0, "http", "example.com:0", NULL, NULL, "example.com", "0", "/", NULL, NULL, 0,
        "http://example.com/"
    },
    {
        "http://example.com:65535/",
        0, "http", "example.com:65535", NULL, NULL, "example.com", "65535", "/", NULL, NULL, 65535
    },
    /* Port out of the valid 0-65535 range must be rejected, not truncated. */
    {
        "http://example.com:65536/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:65616/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:-65456/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    /* A port is made of digits only, leading zeros accepted. */
    {
        "http://example.com:+80/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com: 80/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:-0/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:18446744073709551696/",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "http://example.com:080/",
        0, "http", "example.com:080", NULL, NULL, "example.com", "080", "/", NULL, NULL, 80,
        "http://example.com/"
    },
    {
        "http://example.com:08080/",
        0, "http", "example.com:08080", NULL, NULL, "example.com", "08080", "/", NULL, NULL, 8080
    },
    {
        "https://example.com:80/",
        0, "https", "example.com:80", NULL, NULL, "example.com", "80", "/", NULL, NULL, 80
    },
    {
        "http:///path",
        0, "http", "", NULL, NULL, "", NULL, "/path", NULL, NULL, 80
    },
    {
        "foo://example.com/",
        0, "foo", "example.com", NULL, NULL, "example.com", NULL, "/", NULL, NULL, 0
    },
    {
        "foo://example.com:1234/",
        0, "foo", "example.com:1234", NULL, NULL, "example.com", "1234", "/", NULL, NULL, 1234
    },
    {
        "//example.com:8080/",
        0, NULL, "example.com:8080", NULL, NULL, "example.com", "8080", "/", NULL, NULL, 8080
    },
    /* No authority, no port */
    {
        "http:/path",
        0, "http", NULL, NULL, NULL, NULL, NULL, "/path", NULL, NULL, 0
    },
    {
        "mailto:user@example.com",
        0, "mailto", NULL, NULL, NULL, NULL, NULL, "user@example.com", NULL, NULL, 0
    },
    {
        "//www.apache.org/",
        0, NULL, "www.apache.org", NULL, NULL, "www.apache.org", NULL, "/", NULL, NULL, 0
    },
    {
        "file:image.jpg",
        0, "file", NULL, NULL, NULL, NULL, NULL, "image.jpg", NULL, NULL, 0
    },
    {
        "file:/image.jpg",
        0, "file", NULL, NULL, NULL, NULL, NULL, "/image.jpg", NULL, NULL, 0
    },
    {
        "file:///image.jpg",
        0, "file", "", NULL, NULL, "", NULL, "/image.jpg", NULL, NULL, 0
    },
    {
        "file:///tmp/photos/image.jpg",
        0, "file", "", NULL, NULL, "", NULL, "/tmp/photos/image.jpg", NULL, NULL, 0
    },
    {
        "file:./image.jpg",
        0, "file", NULL, NULL, NULL, NULL, NULL, "./image.jpg", NULL, NULL, 0
    },
    {
        "file:../photos/image.jpg",
        0, "file", NULL, NULL, NULL, NULL, NULL, "../photos/image.jpg", NULL, NULL, 0
    },
    {
        "file+ssh-2:../photos/image.jpg",
        0, "file+ssh-2", NULL, NULL, NULL, NULL, NULL, "../photos/image.jpg", NULL, NULL, 0
    },
    {
        "script/foo.js",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "script/foo.js", NULL, NULL, 0
    },
    {
        "../foo2.js",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "../foo2.js", NULL, NULL, 0
    },
    {
        "foo3.js",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "foo3.js", NULL, NULL, 0
    },
    {
        "_foo/bar",
        0, NULL, NULL, NULL, NULL, NULL, NULL, "_foo/bar", NULL, NULL, 0
    },
    {
        "_foo:/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "2foo:/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        ".foo:/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "-foo:/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "+foo:/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "::/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        ":/bar",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        ":foo",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        ":",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
    {
        "@localhost::8080",
        APR_EGENERAL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0
    },
};

struct uph_test {
    const char *hostinfo;
    apr_status_t rv;
    const char *hostname;
    const char *port_str;
    apr_port_t port;
};

struct uph_test uph_tests[] =
{
    {
        "www.ibm.com:443",
        0, "www.ibm.com", "443", 443
    },
    {
        "[fe80::1]:443",
        0, "fe80::1", "443", 443
    },
    {
        /* https://datatracker.ietf.org/doc/html/rfc6874 */
        "[fe80::1%25iface]:443",
        0, "fe80::1%iface", "443", 443
    },
    {
        /* https://datatracker.ietf.org/doc/html/rfc6874 */
        "[ffff::1%25iface]:443",
        0, "ffff::1%25iface", "443", 443
    },
    {
        "127.0.0.1:443",
        0, "127.0.0.1", "443", 443
    },
    {
        "www.ibm.com:65535",
        0, "www.ibm.com", "65535", 65535
    },
    /* Port out of the valid 0-65535 range must be rejected, not truncated. */
    {
        "www.ibm.com:65536",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "www.ibm.com:-65456",
        APR_EGENERAL, NULL, NULL, 0
    },
    /* A port is made of digits only, leading zeros accepted. */
    {
        "www.ibm.com:+80",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "www.ibm.com: 80",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "www.ibm.com:-0",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "www.ibm.com:18446744073709551696",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "www.ibm.com:080",
        0, "www.ibm.com", "080", 80
    },
    {
        "127.0.0.1",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "[::1]8080",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "[fe80:80",
        APR_EGENERAL, NULL, NULL, 0
    },
    {
        "fe80::80]:443",
        APR_EGENERAL, NULL, NULL, 0
    }
};

#if 0
static void show_info(apr_status_t rv, apr_status_t expected, const apr_uri_t *info)
{
    if (rv != expected) {
        fprintf(stderr, "  actual rv: %d    expected rv:  %d\n", rv, expected);
    }
    else {
        fprintf(stderr,
                "  scheme:           %s\n"
                "  hostinfo:         %s\n"
                "  user:             %s\n"
                "  password:         %s\n"
                "  hostname:         %s\n"
                "  port_str:         %s\n"
                "  path:             %s\n"
                "  query:            %s\n"
                "  fragment:         %s\n"
                "  hostent:          %p\n"
                "  port:             %u\n"
                "  is_initialized:   %u\n"
                "  dns_looked_up:    %u\n"
                "  dns_resolved:     %u\n",
                info->scheme, info->hostinfo, info->user, info->password,
                info->hostname, info->port_str, info->path, info->query,
                info->fragment, info->hostent, info->port, info->is_initialized,
                info->dns_looked_up, info->dns_resolved);
    }
}
#endif

static void test_aup(abts_case *tc, void *data)
{
    int i;
    apr_status_t rv;
    apr_uri_t info;
    struct aup_test *t;
    const char *s = NULL;

    for (i = 0; i < sizeof(aup_tests) / sizeof(aup_tests[0]); i++) {
        char msg[256];

        memset(&info, 0, sizeof(info));
        t = &aup_tests[i];
        rv = apr_uri_parse(p, t->uri, &info);
        apr_snprintf(msg, sizeof msg, "uri '%s': rv=%d not %d", t->uri,
                     rv, t->rv);
        ABTS_ASSERT(tc, msg, rv == t->rv);
        if (t->rv == APR_SUCCESS) {
            ABTS_STR_EQUAL(tc, t->scheme, info.scheme);
            ABTS_STR_EQUAL(tc, t->hostinfo, info.hostinfo);
            ABTS_STR_EQUAL(tc, t->user, info.user);
            ABTS_STR_EQUAL(tc, t->password, info.password);
            ABTS_STR_EQUAL(tc, t->hostname, info.hostname);
            ABTS_STR_EQUAL(tc, t->port_str, info.port_str);
            ABTS_STR_EQUAL(tc, t->path, info.path);
            ABTS_STR_EQUAL(tc, t->query, info.query);
            ABTS_STR_EQUAL(tc, t->user, info.user);
            ABTS_INT_EQUAL(tc, t->port, info.port);

            s = apr_uri_unparse(p, &info, APR_URI_UNP_REVEALPASSWORD);
            ABTS_STR_EQUAL(tc, t->unparsed ? t->unparsed : t->uri, s);

            s = apr_uri_unparse(p, &info, APR_URI_UNP_OMITSITEPART);
            apr_uri_parse(p, s, &info);
            ABTS_STR_EQUAL(tc, info.scheme, NULL);
            ABTS_STR_EQUAL(tc, info.hostinfo, NULL);
            ABTS_STR_EQUAL(tc, info.user, NULL);
            ABTS_STR_EQUAL(tc, info.password, NULL);
            ABTS_STR_EQUAL(tc, info.hostname, NULL);
            ABTS_STR_EQUAL(tc, info.port_str, NULL);
            ABTS_STR_EQUAL(tc, info.path, t->path);
            ABTS_STR_EQUAL(tc, info.query, t->query);
            ABTS_STR_EQUAL(tc, info.user, NULL);
            ABTS_INT_EQUAL(tc, info.port, 0);
        }
    }
}

static void test_uph(abts_case *tc, void *data)
{
    int i;
    apr_status_t rv;
    apr_uri_t info;
    struct uph_test *t;

    for (i = 0; i < sizeof(uph_tests) / sizeof(uph_tests[0]); i++) {
        memset(&info, 0, sizeof(info));
        t = &uph_tests[i];
        rv = apr_uri_parse_hostinfo(p, t->hostinfo, &info);
        ABTS_INT_EQUAL(tc, t->rv, rv);
        if (t->rv == APR_SUCCESS) {
            ABTS_STR_EQUAL(tc, t->hostname, info.hostname);
            ABTS_STR_EQUAL(tc, t->port_str, info.port_str);
            ABTS_INT_EQUAL(tc, t->port, info.port);
        }
    }
}

struct pos_test {
    const char *scheme;
    apr_port_t port;
};

static const struct pos_test pos_tests[] =
{
    /* every scheme recognized */
    { "acap",     APR_URI_ACAP_DEFAULT_PORT },
    { "ftp",      APR_URI_FTP_DEFAULT_PORT },
    { "gopher",   APR_URI_GOPHER_DEFAULT_PORT },
    { "http",     APR_URI_HTTP_DEFAULT_PORT },
    { "https",    APR_URI_HTTPS_DEFAULT_PORT },
    { "imap",     APR_URI_IMAP_DEFAULT_PORT },
    { "ldap",     APR_URI_LDAP_DEFAULT_PORT },
    { "nfs",      APR_URI_NFS_DEFAULT_PORT },
    { "nntp",     APR_URI_NNTP_DEFAULT_PORT },
    { "pop",      APR_URI_POP_DEFAULT_PORT },
    { "prospero", APR_URI_PROSPERO_DEFAULT_PORT },
    { "rtsp",     APR_URI_RTSP_DEFAULT_PORT },
    { "sip",      APR_URI_SIP_DEFAULT_PORT },
    { "snews",    APR_URI_SNEWS_DEFAULT_PORT },
    { "ssh",      APR_URI_SSH_DEFAULT_PORT },
    { "telnet",   APR_URI_TELNET_DEFAULT_PORT },
    { "tip",      APR_URI_TIP_DEFAULT_PORT },
    { "wais",     APR_URI_WAIS_DEFAULT_PORT },
    { "z39.50r",  APR_URI_WAIS_DEFAULT_PORT },
    { "z39.50s",  APR_URI_WAIS_DEFAULT_PORT },
    /* case-insensitive */
    { "HTTP",     APR_URI_HTTP_DEFAULT_PORT },
    { "Https",    APR_URI_HTTPS_DEFAULT_PORT },
    { "Prospero", APR_URI_PROSPERO_DEFAULT_PORT },
    { "sSh",      APR_URI_SSH_DEFAULT_PORT },
    { "Z39.50R",  APR_URI_WAIS_DEFAULT_PORT },
    /* unknown */
    { "",         0 },
    { "h",        0 },
    { "htt",      0 },
    { "httpx",    0 },
    { "https2",   0 },
    { "shttp",    0 },
    { "z39.50",   0 },
    { "z39.50x",  0 },
    { "file",     0 },
    { "mailto",   0 },
    { "unknown",  0 },
};

static void test_port_of_scheme(abts_case *tc, void *data)
{
    apr_size_t i;

    for (i = 0; i < sizeof(pos_tests) / sizeof(pos_tests[0]); i++) {
        const struct pos_test *t = &pos_tests[i];
        char msg[64];

        apr_snprintf(msg, sizeof(msg), "scheme \"%s\"", t->scheme);
        ABTS_ASSERT(tc, msg, apr_uri_port_of_scheme(t->scheme) == t->port);
    }
    ABTS_INT_EQUAL(tc, 0, apr_uri_port_of_scheme(NULL));
}

abts_suite *testuri(abts_suite *suite)
{
    suite = ADD_SUITE(suite);

    abts_run_test(suite, test_aup, NULL);
    abts_run_test(suite, test_uph, NULL);
    abts_run_test(suite, test_port_of_scheme, NULL);

    return suite;
}

