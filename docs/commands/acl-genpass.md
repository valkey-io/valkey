ACL users need a solid password in order to authenticate to the server without
security risks. Such password does not need to be remembered by humans, but
only by computers, so it can be very long and strong (unguessable by an
external attacker). The `ACL GENPASS` command generates such a password. Where
its random bytes come from depends on how Valkey was built.

When Valkey is built with TLS support (`BUILD_TLS=yes`) against OpenSSL 3.0 or
newer, `ACL GENPASS` draws its bytes from OpenSSL's private random generator,
using the provider selected in `openssl.cnf`. This lets deployments that
require secrets from a specific validated cryptographic module use
`ACL GENPASS`. Valkey has no setting for this: the choice of provider is made
entirely in the OpenSSL configuration. If the provider can't supply random
bytes, the command returns an error. It doesn't fall back to the bundled
generator described below. This behavior was added in Valkey 9.2.

All other builds use a bundled generator: builds without TLS, builds against
OpenSSL older than 3.0 or LibreSSL, builds with `BUILD_TLS=module`, and all
versions before Valkey 9.2. At startup, Valkey creates a seed from
/dev/urandom, then uses SHA256 in counter mode, with HMAC-SHA256(seed,counter)
as primitive, to create more random bytes as needed. On systems without
/dev/urandom, the seed comes from a weaker source that is likely still better
than picking a weak password by hand.

With either source (and, for the bundled generator, when /dev/urandom is
available) a password of the default length is strong and can be used for
other purposes in the context of an application, for instance to create unique
session identifiers or other kinds of unguessable and non-colliding IDs. Short
outputs are not strong: `ACL GENPASS 1` returns a single hex character. The
bundled generator is
also very cheap, because it doesn't read /dev/urandom at every call. This means
that the application developer should feel free to use `ACL GENPASS` to create
as many secure pseudorandom strings as needed.

The command output is a hexadecimal representation of a binary string.
By default it emits 256 bits (so 64 hex characters). The user can provide
an argument in form of number of bits to emit from 1 to 4096 to change
the output length. Note that the number of bits provided is always
rounded to the next multiple of 4. So for instance asking for just 1
bit password will result in 4 bits to be emitted, in the form of a single
hex character.

## Reply

* String: pseudorandom data. By default it contains 64 hex characters, representing 256 bits of data. If `bits` was given, the output string length is the number of specified bits (rounded to the next multiple of 4) divided by 4.

## Examples

```
127.0.0.1:6379> ACL GENPASS
"dd721260bfe1b3d9601e7fbab36de6d04e2e67b0ef1c53de59d45950db0dd3cc"
127.0.0.1:6379> ACL GENPASS 32
"355ef3dd"
127.0.0.1:6379> ACL GENPASS 5
"90"
```
