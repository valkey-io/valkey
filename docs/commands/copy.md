This command copies the value stored at the `source` key to the `destination`
key.

By default, the `destination` key is created in the logical database used by the
connection. The `DB` option allows specifying an alternative logical database
index for the destination key. The `REPLACE` option removes the `destination`
key before copying the value to it.

The command returns zero when the `source` key does not exist or when the
`destination` key already exists and the `REPLACE` option is not specified.

When the `DB` option is used, the caller must have ACL permission to access
the specified destination database. See
[database permissions](../topics/acl.md#database-permissions).

If the destination database does not exist yet, `COPY` creates it. When
`maxmemory` is set and that allocation would exceed the limit, `COPY` fails
with an OOM error.

## Reply

One of the following:

* Integer: `1` if _source_ was copied.
* Integer: `0` if _source_ was not copied when the destination key already exists.

## Examples

```
SET dolly "sheep"
COPY dolly clone
GET clone
```
