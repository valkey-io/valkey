#ifndef __CLICOMMON_H
#define __CLICOMMON_H

#include <valkey/valkey.h>
#include "sds.h"
#include <stdint.h>

typedef struct cliSSLconfig {
    /* Requested SNI, or NULL */
    char *sni;
    /* CA Certificate file, or NULL */
    char *cacert;
    /* Directory where trusted CA certificates are stored, or NULL */
    char *cacertdir;
    /* Skip server certificate verification. */
    int skip_cert_verify;
    /* Verify that the server certificate asserts the host being connected to
     * (the --sni name when given, else the connection host). Off by default:
     * the chain is always checked when skip_cert_verify is 0, but the peer
     * identity is only bound when the operator opts in, since cluster node
     * addresses and IP-dialed endpoints often do not match the certificate. */
    int verify_hostname;
    /* Client certificate to authenticate with, or NULL */
    char *cert;
    /* Private key file to authenticate with, or NULL */
    char *key;
    /* Preferred cipher list, or NULL (applies only to <= TLSv1.2) */
    char *ciphers;
    /* Preferred ciphersuites list, or NULL (applies only to TLSv1.3) */
    char *ciphersuites;
} cliSSLconfig;


/* server connection information object, used to describe an ip:port pair, db num user input, and user:pass. */
typedef struct cliConnInfo {
    char *hostip;
    int hostport;
    int input_dbnum;
    char *auth;
    char *user;
} cliConnInfo;

int cliSecureConnection(valkeyContext *c, cliSSLconfig config, const char **err);

ssize_t cliWriteConn(valkeyContext *c, const char *buf, size_t buf_len);

int cliSecureInit(void);

sds readArgFromStdin(void);

sds *getSdsArrayFromArgv(int argc, char **argv, int quoted);

sds unquoteCString(char *str);

void parseUri(const char *uri, const char *tool_name, cliConnInfo *connInfo, int *tls_flag);

void freeCliConnInfo(cliConnInfo connInfo);

sds cliVersion(void);

valkeyContext *valkeyConnectWrapper(enum valkeyConnectionType ct, const char *ip_or_path, int port, const struct timeval tv, int nonblock, int multipath);

/* 62-bit per-thread PRNG (splitmix64), lock-free. Each thread's stream is
 * seeded on first use from the srandom()-seedable global generator. */
uint64_t rand62(void);

#endif /* __CLICOMMON_H */
