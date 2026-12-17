# Pub/Sub subscriptions after authentication

Successful `AUTH`, `HELLO` with `AUTH`, and module authentication check a
client's existing Pub/Sub subscriptions against its new user's channel
permissions. Direct, pattern, and shard subscriptions that the new user may
access stay active. Denied subscriptions are removed, so future publications
no longer select them. Messages already queued for delivery are not retracted.
Failed authentication leaves the current user and subscriptions unchanged.

For each removed subscription, the client receives the corresponding
`unsubscribe`, `punsubscribe`, or `sunsubscribe` notification with the updated
subscription count. RESP3 encodes these notifications as push frames. RESP2
encodes them as Pub/Sub arrays. `AUTH` sends its normal reply before the
notifications. `HELLO` with `AUTH` sends its handshake reply first, then uses
the negotiated RESP version for the notifications.

During `EXEC`, a successful user change removes denied subscriptions before
the next queued command runs. The server records the removed names and sends
remaining unsubscribe notifications after the `EXEC` reply, using the final
RESP version. Their counts step down to the final subscription count. A later
explicit subscribe or unsubscribe acknowledgement for a
name supersedes its pending authentication notification. This preserves the
client's final subscription state without allowing a later command in the
transaction to publish to a denied subscription.

RESP2 clients can encounter a notification after `HELLO 2 AUTH` on an existing
RESP3 subscription, or after a transaction queues `SUBSCRIBE` followed by
`AUTH`. A client using either sequence must consume the resulting unsubscribe
arrays before interpreting the next frame as a new command's reply. Clients
that cannot handle this sequence should use a fresh connection when changing
identity.

`RESET` clears the connection's Pub/Sub state as part of resetting the entire
connection and emits only its `RESET` reply. It does not send individual
unsubscribe notifications.
