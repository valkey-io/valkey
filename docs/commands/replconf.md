The `REPLCONF` command is an internal command.
It is used by a Valkey primary to configure a connected replica.

In cluster mode, `REPLCONF SET-CLUSTER-NODE-ID` records a valid replica ID even before the primary learns about the node through gossip.
The primary must know the node when it selects a replica for failover on shutdown.

## Reply

`OK`.
