/* CLI (command line interface) common methods
 *
 * Copyright (c) 2020, Redis Ltd.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   * Redistributions of source code must retain the above copyright notice,
 *     this list of conditions and the following disclaimer.
 *   * Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *   * Neither the name of Redis nor the names of its contributors may be used
 *     to endorse or promote products derived from this software without
 *     specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "fmacros.h"
#include "cli_common.h"
#include "version.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>
#include "sds.h"
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#ifdef USE_OPENSSL
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <valkey/tls.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#ifdef USE_RDMA
#include <valkey/rdma.h>
#endif

#define UNUSED(V) ((void)V)

char *serverGitSHA1(void);
char *serverGitDirty(void);

#ifdef USE_OPENSSL
/* Canonicalize an IP literal into the textual form that matches an iPAddress
 * SAN, writing it to out and returning 1; return 0 when host is not an IP.
 *
 * A certificate stores an iPAddress SAN as raw bytes, which
 * X509_VERIFY_PARAM_set1_host() does not consult, so IP literals have to be
 * bound through X509_VERIFY_PARAM_set1_ip_asc() instead. The legacy compact
 * IPv4 forms such as 127.1 or a bare integer, which inet_pton rejects but
 * inet_aton and getaddrinfo accept, are normalized to canonical dotted-quad so
 * they match an IPv4 SAN. An IPv4-mapped IPv6 address such as ::ffff:127.0.0.1
 * is deliberately left in its 16-byte IPv6 form: it is a distinct textual
 * identity, and OpenSSL's own matching treats it as not equal to a 4-byte IPv4
 * SAN, so a certificate issued for 127.0.0.1 does not satisfy a connection made
 * to ::ffff:127.0.0.1. */
static int cliCanonicalIP(const char *host, char *out, size_t outlen) {
    struct in_addr in4;
    struct in6_addr in6;

    if (inet_pton(AF_INET6, host, &in6) == 1) {
        return inet_ntop(AF_INET6, &in6, out, outlen) != NULL;
    }
    if (inet_aton(host, &in4) != 0) {
        return inet_ntop(AF_INET, &in4, out, outlen) != NULL;
    }
    return 0;
}
#endif

/* Wrapper around valkeyInitiateTLS to avoid libvalkey_tls dependencies if
 * not building with TLS support.
 */
int cliSecureConnection(valkeyContext *c, cliSSLconfig config, const char **err) {
#ifdef USE_OPENSSL
    static SSL_CTX *ssl_ctx = NULL;

    if (!ssl_ctx) {
        ssl_ctx = SSL_CTX_new(SSLv23_client_method());
        if (!ssl_ctx) {
            *err = "Failed to create SSL_CTX";
            goto error;
        }
        SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
        SSL_CTX_set_verify(ssl_ctx, config.skip_cert_verify ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);

        if (config.cacert || config.cacertdir) {
            if (!SSL_CTX_load_verify_locations(ssl_ctx, config.cacert, config.cacertdir)) {
                *err = "Invalid CA Certificate File/Directory";
                goto error;
            }
        } else {
            if (!SSL_CTX_set_default_verify_paths(ssl_ctx)) {
                *err = "Failed to use default CA paths";
                goto error;
            }
        }

        if (config.cert && !SSL_CTX_use_certificate_chain_file(ssl_ctx, config.cert)) {
            *err = "Invalid client certificate";
            goto error;
        }

        if (config.key && !SSL_CTX_use_PrivateKey_file(ssl_ctx, config.key, SSL_FILETYPE_PEM)) {
            *err = "Invalid private key";
            goto error;
        }
        if (config.ciphers && !SSL_CTX_set_cipher_list(ssl_ctx, config.ciphers)) {
            *err = "Error while configuring ciphers";
            goto error;
        }
#ifdef TLS1_3_VERSION
        if (config.ciphersuites && !SSL_CTX_set_ciphersuites(ssl_ctx, config.ciphersuites)) {
            *err = "Error while setting cypher suites";
            goto error;
        }
#endif
    }

    SSL *ssl = SSL_new(ssl_ctx);
    if (!ssl) {
        *err = "Failed to create SSL object";
        return VALKEY_ERR;
    }

    if (config.sni && !SSL_set_tlsext_host_name(ssl, config.sni)) {
        *err = "Failed to configure SNI";
        SSL_free(ssl);
        return VALKEY_ERR;
    }

    /* Optionally bind the identity we require the peer to prove.
     *
     * SSL_VERIFY_PEER above only establishes that the certificate chains to a
     * trusted issuer. On its own that accepts any certificate from any such
     * issuer, whatever name it asserts. Binding an expected host additionally
     * requires the certificate to carry that name, so a peer that redirected
     * the connection cannot present a valid certificate for a name it controls.
     *
     * This is opt-in (verify_hostname). Many working setups dial an address the
     * certificate does not assert: cluster node addresses learned from CLUSTER
     * NODES and MOVED/ASK replies are usually bare IPs, and operators routinely
     * connect to an IP whose certificate carries only DNS names. Verifying by
     * default would break those, so the chain is always checked but the host is
     * bound only when the operator asks for it.
     *
     * The expected host is the --sni name when the operator supplied one, since
     * that is the identity they asked for, and otherwise the host we connected
     * to. The parameters are set on the SSL object rather than the cached
     * SSL_CTX so that each connection carries its own expected host, which the
     * cluster manager relies on when it connects to a different node per
     * context. Unix sockets assert no network identity, so they are exempt. */
    if (!config.skip_cert_verify && config.verify_hostname && c->connection_type != VALKEY_CONN_UNIX) {
        const char *expected_host = config.sni ? config.sni : c->tcp.host;

        if (expected_host == NULL || expected_host[0] == '\0') {
            *err = "No hostname available to verify the server certificate against; "
                   "use --sni to supply the name to require, or drop --verify-hostname";
            SSL_free(ssl);
            return VALKEY_ERR;
        }

        /* A leading dot turns the name into a suffix match, so ".example.com"
         * would accept a certificate for any host under it. That is never what
         * an operator naming a peer means, and X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS
         * does not prevent it, so refuse the name instead of silently widening
         * what we accept. */
        if (expected_host[0] == '.') {
            *err = "Expected hostname must not start with a dot: a leading dot matches "
                   "every name under that suffix rather than one host";
            SSL_free(ssl);
            return VALKEY_ERR;
        }

        /* A link-local IPv6 address can carry a zone id, as in fe80::1%eth0.
         * The connection keeps it (getaddrinfo needs it), but inet_pton and the
         * iPAddress SAN do not, so match on the address without the zone. */
        char ip_match[INET6_ADDRSTRLEN];
        const char *identity = expected_host;
        const char *zone = strchr(expected_host, '%');
        if (zone != NULL) {
            size_t n = (size_t)(zone - expected_host);
            if (n < sizeof(ip_match)) {
                memcpy(ip_match, expected_host, n);
                ip_match[n] = '\0';
                identity = ip_match;
            }
        }

        X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
        int configured;
        char ip_canon[INET6_ADDRSTRLEN];

        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (cliCanonicalIP(identity, ip_canon, sizeof(ip_canon))) {
            configured = X509_VERIFY_PARAM_set1_ip_asc(param, ip_canon);
        } else {
            /* "localhost." is the absolute form of "localhost" and is valid
             * input, but a DNS SAN never carries the trailing dot, so drop a
             * single one before matching. */
            const char *name = expected_host;
            char host_match[256];
            size_t hlen = strlen(expected_host);
            if (hlen > 1 && expected_host[hlen - 1] == '.' && hlen - 1 < sizeof(host_match)) {
                memcpy(host_match, expected_host, hlen - 1);
                host_match[hlen - 1] = '\0';
                name = host_match;
            }
            configured = X509_VERIFY_PARAM_set1_host(param, name, 0);

            /* Send the verified name as SNI when the operator supplied none.
             * Otherwise an SNI-routed endpoint answers with its default
             * certificate, which will not carry the name we now require. IP
             * literals are never sent as SNI (RFC 6066). */
            if (configured && config.sni == NULL && !SSL_set_tlsext_host_name(ssl, name)) {
                *err = "Failed to configure SNI";
                SSL_free(ssl);
                return VALKEY_ERR;
            }
        }

        if (!configured) {
            *err = "Failed to configure server identity verification";
            SSL_free(ssl);
            return VALKEY_ERR;
        }
    }

    if (valkeyInitiateTLS(c, ssl) == VALKEY_OK) return VALKEY_OK;

    /* An identity mismatch and an untrusted chain are both reported by the
     * library as "certificate verify failed", but the remedy differs, so name
     * the mismatch specifically. ssl is still valid here: on failure
     * valkeyTLSConnect frees only its own wrapper, not the SSL object, so this
     * function still owns ssl and must free it. */
    long verify = SSL_get_verify_result(ssl);
    if (verify == X509_V_ERR_HOSTNAME_MISMATCH || verify == X509_V_ERR_IP_ADDRESS_MISMATCH) {
        *err = "Server certificate does not match the expected host; use --sni to name the "
               "host it was issued for, or drop --verify-hostname to check only the chain";
    }
    SSL_free(ssl);
    return VALKEY_ERR;

error:
    SSL_CTX_free(ssl_ctx);
    ssl_ctx = NULL;
    return VALKEY_ERR;
#else
    (void)config;
    (void)c;
    (void)err;
    return VALKEY_OK;
#endif
}

/* Wrapper around libvalkey to allow arbitrary reads and writes.
 *
 * We piggybacks on top of libvalkey to achieve transparent TLS support,
 * and use its internal buffers so it can co-exist with commands
 * previously/later issued on the connection.
 *
 * Interface is close to enough to read()/write() so things should mostly
 * work transparently.
 */

/* Write a raw buffer through a valkeyContext. If we already have something
 * in the buffer (leftovers from libvalkey operations) it will be written
 * as well.
 */
ssize_t cliWriteConn(valkeyContext *c, const char *buf, size_t buf_len) {
    int done = 0;

    /* Append data to buffer which is *usually* expected to be empty
     * but we don't assume that, and write.
     */
    c->obuf = sdscatlen(c->obuf, buf, buf_len);
    if (valkeyBufferWrite(c, &done) == VALKEY_ERR) {
        if (!(c->flags & VALKEY_BLOCK)) errno = EAGAIN;

        /* On error, we assume nothing was written and we roll back the
         * buffer to its original state.
         */
        if (sdslen(c->obuf) > buf_len)
            sdsrange(c->obuf, 0, -(buf_len + 1));
        else
            sdsclear(c->obuf);

        return -1;
    }

    /* If we're done, free up everything. We may have written more than
     * buf_len (if c->obuf was not initially empty) but we don't have to
     * tell.
     */
    if (done) {
        sdsclear(c->obuf);
        return buf_len;
    }

    /* Write was successful but we have some leftovers which we should
     * remove from the buffer.
     *
     * Do we still have data that was there prior to our buf? If so,
     * restore buffer to it's original state and report no new data was
     * written.
     */
    if (sdslen(c->obuf) > buf_len) {
        sdsrange(c->obuf, 0, -(buf_len + 1));
        return 0;
    }

    /* At this point we're sure no prior data is left. We flush the buffer
     * and report how much we've written.
     */
    size_t left = sdslen(c->obuf);
    sdsclear(c->obuf);
    return buf_len - left;
}

/* Wrapper around OpenSSL (libssl and libcrypto) initialisation
 */
int cliSecureInit(void) {
#ifdef USE_OPENSSL
    ERR_load_crypto_strings();
    SSL_load_error_strings();
    SSL_library_init();
#endif
    return VALKEY_OK;
}

/* Create an sds from stdin */
sds readArgFromStdin(void) {
    char buf[1024];
    sds arg = sdsempty();

    while (1) {
        int nread = read(fileno(stdin), buf, 1024);

        if (nread == 0)
            break;
        else if (nread == -1) {
            perror("Reading from standard input");
            exit(1);
        }
        arg = sdscatlen(arg, buf, nread);
    }
    return arg;
}

/* Create an sds array from argv, either as-is or by dequoting every
 * element. When quoted is non-zero, may return a NULL to indicate an
 * invalid quoted string.
 *
 * The caller should free the resulting array of sds strings with
 * sdsfreesplitres().
 */
sds *getSdsArrayFromArgv(int argc, char **argv, int quoted) {
    sds *res = sds_malloc(sizeof(sds) * argc);

    for (int j = 0; j < argc; j++) {
        if (quoted) {
            sds unquoted = unquoteCString(argv[j]);
            if (!unquoted) {
                while (--j >= 0) sdsfree(res[j]);
                sds_free(res);
                return NULL;
            }
            res[j] = unquoted;
        } else {
            res[j] = sdsnew(argv[j]);
        }
    }

    return res;
}

/* Unquote a null-terminated string and return it as a binary-safe sds. */
sds unquoteCString(char *str) {
    int count;
    sds *unquoted = sdssplitargs(str, &count);
    sds res = NULL;

    if (unquoted && count == 1) {
        res = unquoted[0];
        unquoted[0] = NULL;
    }

    if (unquoted) sdsfreesplitres(unquoted, count);

    return res;
}


/* URL-style percent decoding. */
#define isHexChar(c) (isdigit(c) || ((c) >= 'a' && (c) <= 'f'))
#define decodeHexChar(c) (isdigit(c) ? (c) - '0' : (c) - 'a' + 10)
#define decodeHex(h, l) ((decodeHexChar(h) << 4) + decodeHexChar(l))

static sds percentDecode(const char *pe, size_t len) {
    const char *end = pe + len;
    sds ret = sdsempty();
    const char *curr = pe;

    while (curr < end) {
        if (*curr == '%') {
            if ((end - curr) < 2) {
                fprintf(stderr, "Incomplete URI encoding\n");
                exit(1);
            }

            char h = tolower(*(++curr));
            char l = tolower(*(++curr));
            if (!isHexChar(h) || !isHexChar(l)) {
                fprintf(stderr, "Illegal character in URI encoding\n");
                exit(1);
            }
            char c = decodeHex(h, l);
            ret = sdscatlen(ret, &c, 1);
            curr++;
        } else {
            ret = sdscatlen(ret, curr++, 1);
        }
    }

    return ret;
}

/* Parse a URI and extract the server connection information.
 * URI scheme is based on the provisional specification[1] excluding support
 * for query parameters. Valid URIs are:
 *   scheme:    "valkey://" or "valkeys://" or "redis://" or "rediss://"
 *   authority: [[<username> ":"] <password> "@"] [<hostname> [":" <port>]]
 *   path:      ["/" [<db>]]
 *
 *  [1]: https://www.iana.org/assignments/uri-schemes/prov/redis */
void parseUri(const char *uri, const char *tool_name, cliConnInfo *connInfo, int *tls_flag) {
#ifdef USE_OPENSSL
    UNUSED(tool_name);
#else
    UNUSED(tls_flag);
#endif

    const char *scheme = "valkey://";
    const char *tlsscheme = "valkeys://";
    /* We need to support redis:// and rediss:// too for compatibility. */
    const char *redisScheme = "redis://";
    const char *redisTlsscheme = "rediss://";
    const char *curr = uri;
    const char *end = uri + strlen(uri);
    const char *userinfo, *username, *port, *host, *path;

    /* URI must start with a valid scheme. */
    if (!strncasecmp(tlsscheme, curr, strlen(tlsscheme)) ||
        !strncasecmp(redisTlsscheme, curr, strlen(redisTlsscheme))) {
#ifdef USE_OPENSSL
        *tls_flag = 1;
        const char *del = strstr(curr, "://");
        curr += (del - curr) + 3;
#else
        char *copy = strdup(curr);
        char *curr_scheme = strtok(copy, "://");
        fprintf(stderr, "%s:// is only supported when %s is compiled with OpenSSL\n", curr_scheme, tool_name);
        free(copy);
        exit(1);
#endif
    } else if (!strncasecmp(scheme, curr, strlen(scheme)) || !strncasecmp(redisScheme, curr, strlen(redisScheme))) {
        const char *del = strstr(curr, "://");
        curr += (del - curr) + 3;
    } else {
        fprintf(stderr, "Invalid URI scheme\n");
        exit(1);
    }
    if (curr == end) return;

    /* Extract user info. */
    if ((userinfo = strchr(curr, '@'))) {
        if ((username = strchr(curr, ':')) && username < userinfo) {
            connInfo->user = percentDecode(curr, username - curr);
            curr = username + 1;
        }

        connInfo->auth = percentDecode(curr, userinfo - curr);
        curr = userinfo + 1;
    }
    if (curr == end) return;

    /* Extract host and port. */
    path = strchr(curr, '/');
    if (*curr != '/') {
        host = path ? path - 1 : end;
        if (*curr == '[') {
            curr += 1;
            if ((port = strchr(curr, ']'))) {
                if (*(port + 1) == ':') {
                    connInfo->hostport = atoi(port + 2);
                }
                host = port - 1;
            }
        } else {
            if ((port = strchr(curr, ':'))) {
                connInfo->hostport = atoi(port + 1);
                host = port - 1;
            }
        }
        sdsfree(connInfo->hostip);
        connInfo->hostip = sdsnewlen(curr, host - curr + 1);
    }
    curr = path ? path + 1 : end;
    if (curr == end) return;

    /* Extract database number. */
    connInfo->input_dbnum = atoi(curr);
}

void freeCliConnInfo(cliConnInfo connInfo) {
    if (connInfo.hostip) sdsfree(connInfo.hostip);
    if (connInfo.auth) sdsfree(connInfo.auth);
    if (connInfo.user) sdsfree(connInfo.user);
}

sds cliVersion(void) {
    sds version = sdscatprintf(sdsempty(), "%s", VALKEY_VERSION);

    /* Add git commit and working tree status when available. */
    if (strtoll(serverGitSHA1(), NULL, 16)) {
        version = sdscatprintf(version, " (git:%s", serverGitSHA1());
        if (strtoll(serverGitDirty(), NULL, 10)) version = sdscatprintf(version, "-dirty");
        version = sdscat(version, ")");
    }
    return version;
}

/* This is a wrapper to call valkeyConnect or valkeyConnectWithTimeout. */
valkeyContext *valkeyConnectWrapper(enum valkeyConnectionType ct, const char *ip_or_path, int port, const struct timeval tv, int nonblock, int multipath) {
    valkeyOptions options = {0};

    switch (ct) {
    case VALKEY_CONN_TCP:
        VALKEY_OPTIONS_SET_TCP(&options, ip_or_path, port);
        break;

    case VALKEY_CONN_UNIX:
        VALKEY_OPTIONS_SET_UNIX(&options, ip_or_path);
        break;

    case VALKEY_CONN_RDMA:
#ifdef USE_RDMA
        VALKEY_OPTIONS_SET_RDMA(&options, ip_or_path, port);
        break;
#else
        assert(0); /* requesting RDMA connection without RDMA support??? */
#endif

    default:
        assert(0); /* this should not happen */
    }

    if (tv.tv_sec || tv.tv_usec) {
        options.connect_timeout = &tv;
    }

    if (nonblock) {
        options.options |= VALKEY_OPT_NONBLOCK;
    }

    if (multipath) {
        assert(ct == VALKEY_CONN_TCP); /* caller should make sure multipath is available for TCP only */
        options.options |= VALKEY_OPT_MPTCP;
    }

    return valkeyConnectWithOptions(&options);
}

/* 62-bit thread-local PRNG. glibc random() serializes every caller on a
 * process-wide lock, which makes it a scalability bottleneck when called
 * per command from many threads (valkey-benchmark placeholder replacement,
 * fuzzer worker threads). Each thread runs an independent splitmix64
 * stream instead, seeded on first use from the global (srandom() seedable)
 * generator. With a fixed srandom() seed, per-thread streams are seeded
 * deterministically, but which stream a given thread receives depends on
 * the scheduling order of first use. */
static _Thread_local uint64_t rand62_state = 0;

uint64_t rand62(void) {
    if (rand62_state == 0) {
        rand62_state = ((uint64_t)random() << 31) ^ (uint64_t)random();
        if (rand62_state == 0) rand62_state = 0x9E3779B97F4A7C15ULL;
    }
    uint64_t z = (rand62_state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return (z ^ (z >> 31)) & ((1ULL << 62) - 1);
}
