`CLUSTER CANCELSLOTMIGRATIONS` cancels all in progress
[atomic slot migrations](../topics/atomic-slot-migration.md) initiated through
[`CLUSTER MIGRATESLOTS`](cluster-migrateslots.md).

Only slot migrations initiated on this node are cancelled. If this node is the
target of a slot migration, the cancellation must be performed on the source
node.

A migration that has already granted failover to the target can no longer be
cancelled, because the target may already own the slots. It stays active until
the target takes over the slots or the write pause on this node times out. In
that case the command still cancels the other migrations, then returns an error.

Because the migrations being cancelled may touch keys in any database, the
caller must have ACL access to all databases (the `alldbs` rule). See
[database permissions](../topics/acl.md#database-permissions).
