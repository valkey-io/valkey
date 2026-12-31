`CLUSTER INFO` provides [`INFO`](info.md) style information about Valkey Cluster vital parameters.
The following fields are always present in the reply:

```
cluster_state:ok
cluster_slots_assigned:16384
cluster_slots_ok:16384
cluster_slots_pfail:0
cluster_slots_fail:0
cluster_nodes_pfail:0
cluster_nodes_fail:0
cluster_voting_nodes_pfail:0
cluster_voting_nodes_fail:0
cluster_known_nodes:6
cluster_size:3
cluster_current_epoch:6
cluster_my_epoch:2
cluster_config_save_status:ok
cluster_config_last_save_time:1788000000
cluster_stats_messages_sent:1483972
cluster_stats_messages_received:1483968
cluster_stats_bytes_sent:3248192
cluster_stats_bytes_received:3248080
cluster_stats_pubsub_bytes_sent:0
cluster_stats_pubsub_bytes_received:0
cluster_stats_module_bytes_sent:0
cluster_stats_module_bytes_received:0
total_cluster_links_buffer_limit_exceeded:0
total_cluster_links_established_inbound:5
total_cluster_links_established_outbound:5
cluster_io_threaded_reads_processed:0
cluster_io_threaded_writes_processed:0
cluster_io_threaded_accepts_processed:0
cluster_io_main_thread_fallbacks:0
```

* `cluster_state`: State is `ok` if the node is able to receive queries. `fail` if there is at least one hash slot which is unbound (no node associated), in error state (node serving it is flagged with FAIL flag), or if the majority of primaries can't be reached by this node.
* `cluster_slots_assigned`: Number of slots which are associated to some node (not unbound). This number should be 16384 for the node to work properly, which means that each hash slot should be mapped to a node.
* `cluster_slots_ok`: Number of hash slots mapping to a node not in `FAIL` or `PFAIL` state.
* `cluster_slots_pfail`: Number of hash slots mapping to a node in `PFAIL` state. Note that those hash slots still work correctly, as long as the `PFAIL` state is not promoted to `FAIL` by the failure detection algorithm. `PFAIL` only means that we are currently not able to talk with the node, but may be just a transient error.
* `cluster_slots_fail`: Number of hash slots mapping to a node in `FAIL` state. If this number is not zero the node is not able to serve queries unless `cluster-require-full-coverage` is set to `no` in the configuration.
* `cluster_nodes_pfail`: Number of nodes in `PFAIL` state. A non-zero value indicates one or more nodes have been detected as unreachable but have not yet been confirmed as failed by a quorum of voting nodes.
* `cluster_nodes_fail`: Number of nodes in `FAIL` state. A non-zero value indicates one or more nodes are unreachable and have been marked as failed by a quorum of voting nodes.
* `cluster_voting_nodes_pfail`: Number of voting nodes in `PFAIL` state. A non-zero value indicates one or more primary nodes serving at least one slot are unreachable but not yet confirmed as failed by a quorum of voting nodes.
* `cluster_voting_nodes_fail`: Number of voting nodes in `FAIL` state. A non-zero value indicates one or more primary nodes serving at least one slot have been marked as failed by a quorum of voting nodes.
* `cluster_known_nodes`: The total number of known nodes in the cluster, including nodes in [`HANDSHAKE`](../topics/cluster-spec.md#node-handshake) state that may not currently be proper members of the cluster.
* `cluster_size`: The number of primary nodes serving at least one hash slot in the cluster.
* `cluster_current_epoch`: The local [Current Epoch](../topics/cluster-spec.md#cluster-current-epoch). This is used in order to create unique increasing version numbers during fail overs.
* `cluster_my_epoch`: The [Config Epoch](../topics/cluster-spec.md#configuration-epoch) of the node we are talking with. This is the current configuration version assigned to this node.
* `cluster_config_save_status`: Result of the last save of the cluster configuration file (`nodes.conf`), either `ok` or `err`. Available since Valkey 9.2.
* `cluster_config_last_save_time`: Unix time of the last successful save of the cluster configuration file. Available since Valkey 9.2.
* `cluster_stats_messages_sent`: Number of messages sent via the cluster node-to-node binary bus.
* `cluster_stats_messages_received`: Number of messages received via the cluster node-to-node binary bus.
* `cluster_stats_bytes_sent`: Number of bytes sent via the cluster node-to-node binary bus, across all message types. Added in Valkey 9.1.
* `cluster_stats_bytes_received`: Number of bytes received via the cluster node-to-node binary bus, across all message types. Added in Valkey 9.1.
* `cluster_stats_pubsub_bytes_sent` and `cluster_stats_pubsub_bytes_received`: The portion of `cluster_stats_bytes_sent` and `cluster_stats_bytes_received` used by Pub/Sub global publish and sharded publish propagation, see [Pubsub](../topics/pubsub.md). Added in Valkey 9.1.
* `cluster_stats_module_bytes_sent` and `cluster_stats_module_bytes_received`: The portion of `cluster_stats_bytes_sent` and `cluster_stats_bytes_received` used by module cluster API messages. Added in Valkey 9.1.
* `total_cluster_links_buffer_limit_exceeded`: Accumulated count of cluster links freed due to exceeding the `cluster-link-sendbuf-limit` configuration.
* `total_cluster_links_established_inbound`: Accumulated count of inbound cluster links established with other nodes. Available since Valkey 9.2.
* `total_cluster_links_established_outbound`: Accumulated count of outbound cluster links established with other nodes. Available since Valkey 9.2.
* `cluster_io_threaded_reads_processed`: Number of cluster bus read operations completed by the I/O threads. Added in Valkey 9.2.
* `cluster_io_threaded_writes_processed`: Number of cluster bus write operations completed by the I/O threads. Added in Valkey 9.2.
* `cluster_io_threaded_accepts_processed`: Number of inbound cluster bus TLS accepts (handshakes) completed by the I/O threads. Added in Valkey 9.2.
* `cluster_io_main_thread_fallbacks`: Number of cluster bus read, write, or inbound TLS accept operations performed on the main thread because they could not be offloaded to the I/O threads, either because no I/O threads were active or because the I/O job queue was full. I/O threads are only activated under load, so on a lightly loaded node most cluster bus I/O is expected to be counted here. Added in Valkey 9.2.

The following message-related fields may be included in the reply if the value is not 0:
Each message type includes statistics on the number of messages sent and received.
Here are the explanation of these fields:
]
* `cluster_stats_messages_ping_sent` and `cluster_stats_messages_ping_received`: Cluster bus PING (not to be confused with the client command [`PING`](ping.md).
* `cluster_stats_messages_pong_sent` and `cluster_stats_messages_pong_received`: PONG (reply to PING).
* `cluster_stats_messages_meet_sent` and `cluster_stats_messages_meet_received`: Handshake message sent to a new node, either through gossip or [`CLUSTER MEET`](cluster-meet.md).
* `cluster_stats_messages_fail_sent` and `cluster_stats_messages_fail_received`: Mark node xxx as failing.
* `cluster_stats_messages_publish_sent` and `cluster_stats_messages_publish_received`: Pub/Sub Publish propagation, see [Pubsub](../topics/pubsub.md).
* `cluster_stats_messages_auth-req_sent` and `cluster_stats_messages_auth-req_received`: Replica initiated leader election to replace its primary.
* `cluster_stats_messages_auth-ack_sent` and `cluster_stats_messages_auth-ack_received`: Message indicating a vote during leader election.
* `cluster_stats_messages_update_sent` and `cluster_stats_messages_update_received`: Another node slots configuration.
* `cluster_stats_messages_mfstart_sent` and `cluster_stats_messages_mfstart_received`: Pause clients for manual failover.
* `cluster_stats_messages_module_sent` and `cluster_stats_messages_module_received`: Module cluster API message.
* `cluster_stats_messages_publishshard_sent` and `cluster_stats_messages_publishshard_received`: Pub/Sub Publish shard propagation, see [Sharded Pubsub](../topics/pubsub.md#sharded-pub-sub).

More information about the Current Epoch and Config Epoch variables are available in the [Valkey Cluster specification document](../topics/cluster-spec.md#cluster-current-epoch).

## Reply

Verbatim string: A map between named fields and values in the form of `<field>:<value>` lines separated by newlines composed by the two bytes `CRLF`.
