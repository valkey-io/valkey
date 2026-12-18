---
title: "TLS"
description: Valkey TLS support
---

SSL/TLS is supported by Valkey as an optional feature
that needs to be enabled at compile time. See the 
[Valkey build guide](https://github.com/valkey-io/valkey#building-valkey-using-makefile) 
for more details.

## Quick start

To start a TLS-enabled Valkey server:

    ./src/valkey-server \
        --tls-port 6379 --port 0 \
        --tls-cert-file /path/to/server.crt \
        --tls-key-file /path/to/server.key \
        --tls-ca-cert-file /path/to/ca.crt

To connect to this TLS-enabled Valkey server with `valkey-cli`:

    ./src/valkey-cli --tls \
        --cert /path/to/client.crt \
        --key /path/to/client.key \
        --cacert /path/to/ca.crt

## TLS listening port

The `tls-port` configuration directive enables accepting SSL/TLS connections on
the specified port. This is **in addition** to listening on `port` for TCP
connections, so it is possible to access Valkey on different ports using TLS and
non-TLS connections simultaneously.

You may specify `port 0` to disable the non-TLS port completely. To enable only
TLS on the default Valkey port, use:

```
port 0
tls-port 6379
```

## TLS material configuration

To enable TLS, Valkey must be configured with the appropriate X.509
certificates and private keys.

**Server certificate and key**

When acting as a TLS server, Valkey requires a server certificate and
private key, configured using:

```
tls-cert-file /path/to/valkey.crt
tls-key-file /path/to/valkey.key
```

**CA certificate configuration**

A trusted Certificate Authority (CA) must be configured in order to
validate peer certificates. This can be done by specifying either a CA
certificate bundle file or a directory containing CA certificates:

```
tls-ca-cert-file /path/to/ca.crt
tls-ca-cert-dir /path/to/ca-certs/
```

**Alternate server certificate and key**

If `tls-cert-file` uses an algorithm that doesn't have wide support yet,
for example ML-DSA or other Post-Quantum Cryptography (PQC) algorithms,
older clients may not be able to connect to the server using these certificates.
Users can configure Valkey with an alternative certificate and private key
to fall back to in cases like this. This functionality was added in Valkey 9.2.
The alternate certificate **must** use a different algorithm than the main one
(for example: two RSA certificates won't work). Both certificates are offered
to the peer, but which one is picked is negotiated from the signature algorithms
that both sides support, and `tls-prefer-server-ciphers` decides whose preference
order wins. This is configured using:

```
tls-alt-cert-file /path/to/valkey-rsa.crt
tls-alt-key-file /path/to/valkey-rsa.key
```

**Client certificate and key (mutual TLS)**

When mutual TLS (mTLS) is enabled, Valkey can be configured with a client
certificate and private key to authenticate itself to connecting peers:

```
tls-client-cert-file /path/to/client.crt
tls-client-key-file /path/to/client.key
```

**Key passphrases**

If a private key is encrypted using a passphrase, the passphrase can be specified
for the server, alternate, and/or client keys using:

```
tls-key-file-pass pass1
tls-alt-key-file-pass pass2
tls-client-key-file-pass pass3
```

**Automatic TLS material reload**

Valkey can automatically reload TLS materials at a specified interval
(in seconds), the default value is 0 (disabled). Reloading is performed in a background
thread, so it does not block the main server thread. For example, to reload materials daily:

```
tls-auto-reload-interval 86400
```

**TLS material validation**

Valkey performs validation on all TLS materials whenever they are loaded
or reloaded. If any check fails, the load operation will fail immediately,
preventing Valkey from using invalid TLS materials.

The validation ensures that:

- TLS files are not empty or malformed
- Certificates match their corresponding private keys
- Certificates are within their valid time period, as configured by
  `tls-cert-validation`

`tls-cert-validation` selects which certificates must be within their valid
time period when TLS materials are loaded:

- `off`: skips these additional validity checks.
- `leaf` (default): validates the configured leaf certificates
  (`tls-cert-file`, `tls-alt-cert-file` and `tls-client-cert-file`).
- `all`: validates the configured leaf certificates and every CA certificate
  in `tls-ca-cert-file` and `tls-ca-cert-dir`. Every certificate file in the
  directory is checked, and an empty directory is rejected. With this option,
  an expired CA left in the trust store, for example after a CA rotation,
  prevents Valkey from starting.

These checks only decide whether certificates are accepted at load time. They
don't change which CAs are trusted. Even with `off`, OpenSSL still verifies
peer certificates during the TLS handshake as usual, including their validity
periods.

## Client certificate authentication

By default, Valkey uses mutual TLS and requires clients to present a
valid certificate verified against trusted root CAs configured via
`tls-ca-cert-file` or `tls-ca-cert-dir`. You may use `tls-auth-clients no` 
to disable client authentication.

The verification of client certificates doesn't by default authenticate the 
client as a user. It only controls whether the client can connect or not. 
The client can use the `AUTH` or the `HELLO` command to authenticate using 
username and password after connecting.

To let clients authenticate as a user with one of the identities in the client 
certificate, configure `tls-auth-clients-user`.
When enabled, Valkey automatically authenticates TLS clients as Valkey ACL users
by extracting a field from the client certificate and looking up a matching user.
If no match is found, the client remains as the default user.
When using this feature, it is recommended to configure users without passwords 
so that authentication is enforced exclusively through mTLS certificates:
```
ACL SETUSER client-user on allcommands allkeys
```

## Replication

A Valkey primary server handles connecting clients and replica servers in the same
way, so the above `tls-port` and `tls-auth-clients` directives apply to
replication links as well.

On the replica server side, it is necessary to specify `tls-replication yes` to
use TLS for outgoing connections to the primary.

## Cluster

When Valkey Cluster is used, use `tls-cluster yes` in order to enable TLS for the
cluster bus and cross-node connections.

## Sentinel

Sentinel inherits its networking configuration from the common Valkey
configuration, so all of the above applies to Sentinel as well.

When connecting to primary servers, Sentinel will use the `tls-replication`
directive to determine if a TLS or non-TLS connection is required.

In addition, the very same `tls-replication` directive will determine whether Sentinel's
port, that accepts connections from other Sentinels, will support TLS as well. That is,
Sentinel will be configured with `tls-port` if and only if `tls-replication` is enabled. 

## Additional configuration

Additional TLS configuration is available to control the choice of TLS protocol
versions, ciphers and cipher suites, etc. Please consult the self documented
`valkey.conf` for more information.

## OpenSSL configuration file

Valkey loads the OpenSSL configuration file at startup, so TLS settings that
Valkey has no directive for can be set there. Settings in the `system_default`
section apply to every TLS connection the server makes, including replication
and cluster bus connections. The available settings are listed in the OpenSSL
[`SSL_CONF_cmd(3)`](https://docs.openssl.org/3.5/man3/SSL_CONF_cmd/) documentation.

```
openssl_conf = openssl_init

[openssl_init]
ssl_conf = ssl_module

[ssl_module]
system_default = tls_defaults

[tls_defaults]
# One setting per line, for example:
Groups = X25519MLKEM768
```

Point Valkey at the file with the `OPENSSL_CONF` environment variable:

```
OPENSSL_CONF=/path/to/openssl.cnf valkey-server /path/to/valkey.conf
```

## Post-quantum key exchange

Traffic recorded today could be decrypted later by a quantum computer that can
break the elliptic curve key exchange TLS uses now. Hybrid post-quantum key
exchange protects against this by combining a classical group such as X25519
with ML-KEM, the key encapsulation mechanism standardized in NIST FIPS 203.
The connection stays secure as long as either ML-KEM or elliptic curve key exchange are secure.

Valkey uses the key exchange groups provided by the OpenSSL library it was built
against. OpenSSL 3.5 and later support the hybrid group `X25519MLKEM768` and
prefer it by default. A Valkey server built with OpenSSL 3.5 or later uses it
with any client that supports it, without extra configuration. The official
Valkey container images ship OpenSSL 3.5. Earlier OpenSSL versions, including
the 3.0 series shipped by many long-term support distributions, do not support
ML-KEM.

Keep these points in mind:

* Post-quantum key exchange requires TLS 1.3. If you set `tls-protocols`, make
  sure it includes `TLSv1.3`.
* Both sides of a connection must support it. This includes clients, replicas,
  and cluster nodes that connect to each other. If one side does not support
  it, the connection falls back to a classical group.

To check what a server negotiates, connect with an OpenSSL 3.5 or later client:

```
openssl s_client -connect 127.0.0.1:6379 -tls1_3 -groups X25519MLKEM768 </dev/null 2>&1 | grep -i negotiated
```

A server that supports it prints:

```
Negotiated TLS1.3 group: X25519MLKEM768
```

A server that does not support it prints `<NULL>` as the group.

Use `tls-groups`, added in Valkey 9.2.2, to change the key exchange groups.
It takes a colon-separated list in order of preference, applies to every TLS
connection the server accepts or makes, including replication and cluster bus
connections, and can be changed at runtime with `CONFIG SET`. This example
requires post-quantum key exchange and rejects clients that support only
classical groups:

```
tls-protocols "TLSv1.3"
tls-groups X25519MLKEM768
```

To prefer post-quantum key exchange while still accepting classical clients,
put it in its own group tuple with `/`, for example
`tls-groups X25519MLKEM768/X25519:secp256r1`. Without the `/`, a client that
sends only an `X25519` key share is served `X25519`.
`valkey-cli` and `valkey-benchmark` take the same list with `--tls-groups`.

Versions without `tls-groups` can set `Groups` in an
[OpenSSL configuration file](#openssl-configuration-file) instead, for example
`Groups = X25519MLKEM768`.

## Performance considerations

TLS adds a layer to the communication stack with overheads due to writing/reading to/from an SSL connection, encryption/decryption and integrity checks. Consequently, using TLS results in a decrease of the achievable throughput per Valkey instance.
