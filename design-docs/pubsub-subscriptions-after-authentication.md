# Pub/Sub subscriptions after authentication

Successful `AUTH`, `HELLO` with `AUTH`, and module authentication check a
client's existing Pub/Sub subscriptions against its new user's channel
permissions. Direct, pattern, and shard subscriptions that the new user may
access stay active. Denied subscriptions are removed, so future publications
no longer select them.
Failed authentication leaves the current user and subscriptions unchanged.

For each removed subscription on a RESP3 connection, the client receives the
corresponding `unsubscribe`, `punsubscribe`, or `sunsubscribe` push with the
updated subscription count. `AUTH` and `HELLO` with `AUTH` send their normal
replies before these pushes. If the resulting protocol is RESP2 and any
subscription is removed, the server sends the normal command reply and closes
the connection without unsolicited Pub/Sub arrays. A RESP2 connection with no
removed subscriptions stays open.

During `EXEC`, a successful user change removes denied subscriptions before
the next queued command runs. The server records the removed names and sends
remaining unsubscribe pushes after the `EXEC` reply if the final protocol is
RESP3. Their counts step down to the final subscription count. A later explicit
subscribe or named unsubscribe acknowledgement for a name supersedes its
pending authentication notification. A mass unsubscribe leaves named
authentication notifications pending. If the final protocol is RESP2 and any
notification is still owed, the server sends the full `EXEC` reply and then
closes without sending the pending notifications. This preserves the client's
final subscription state without allowing a later command in the transaction
to publish to a denied subscription.

An existing Valkey limitation remains: a queued `SUBSCRIBE` with multiple
channel names can misframe the `EXEC` response (see `tests/unit/pubsub.tcl`).
The RESP2 close path does not repair that separate transaction framing issue.

RESP2 has no distinct push frame. An unsolicited unsubscribe array after
`HELLO 2 AUTH` or `EXEC` can be mistaken for the next command's reply by a
client library. Closing after the normal reply makes the subscription state
unambiguous. Clients should reconnect under the new identity to subscribe
again.

`RESET` clears the connection's Pub/Sub state as part of resetting the entire
connection and emits only its `RESET` reply. It does not send individual
unsubscribe notifications.
