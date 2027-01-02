---
title: "ACL"
description: Valkey Access Control List
---

The Valkey ACL, short for Access Control List, is a feature that allows certain connections to be limited in terms of the commands that can be executed and the keys that can be accessed.
The way it works is that, after connecting, a client is required to either provide a username and a valid password, or a valid TLS certificate to authenticate.
If authentication succeeded, the connection is associated with a given user and the limits the user has.
Valkey can be configured so that new connections are already authenticated with a "default" user (this is the default configuration).
Configuring the default user has, as a side effect, the ability to provide only a specific subset of functionalities to connections that are not explicitly authenticated.

The standard way to authenticate is the two-argument form of the `AUTH` command:

    AUTH <username> <password>

If the password is valid matches, the connection will be authenticated to the user with the name `<username>`.

When the single argument form of the command is used, where only the password is specified, it is assumed that the implicit username is "default".

    AUTH <password>

This form authenticates against the "default" user's password, either set by ACLs or by setting `requirepass`.

## When ACLs are useful

Before using ACLs, you may want to ask yourself what's the goal you want to
accomplish by implementing this layer of protection. Normally there are
two main goals that are well served by ACLs:

1. You want to improve security by restricting the access to commands and keys, so that untrusted clients have no access and trusted clients have just the minimum access level to the database in order to perform the work needed. For instance, certain clients may just be able to execute read only commands.
2. You want to improve operational safety, so that processes or humans accessing Valkey are not allowed to damage the data or the configuration due to software errors or manual mistakes. For instance, there is no reason for a worker that fetches delayed jobs from Valkey to be able to call the `FLUSHALL` command.

Another typical usage of ACLs is related to managed Valkey instances. Valkey is
often provided as a managed service both by internal company teams that handle
the Valkey infrastructure for the other internal customers they have, or is
provided in a software-as-a-service setup by cloud providers. In both
setups, we want to be sure that configuration commands are excluded for the
customers.

## Configure ACLs with the ACL command

ACLs are defined using a DSL (domain specific language) that describes what
a given user is allowed to do. Such rules are always implemented from the
first to the last, left-to-right, because sometimes the order of the rules is
important to understand what the user is really able to do.

By default there is a single user defined, called *default*. We
can use the `ACL LIST` command in order to check the currently active ACLs
and verify what the configuration of a freshly started, defaults-configured
Valkey instance is:

    > ACL LIST
    1) "user default on nopass ~* &* +@all"

The command above reports the list of users in the same format that is
used in the Valkey configuration files, by translating the current ACLs set
for the users back into their description. If [roles](#roles) are defined,
they are reported first, in lines starting with "role".

The first two words in each line are "user" followed by the username. The
next words are ACL rules that describe different things. We'll show how the rules work in detail, but for now it is enough to say that the default
user is configured to be active (on), to require no password (nopass), to
access every possible key (`~*`) and Pub/Sub channel (`&*`), every
database, and be able to call every possible command (`+@all`).

Also, in the special case of the default user, having the *nopass* rule means
that new connections are automatically authenticated with the default user
without any explicit `AUTH` call needed.

## ACL rules

The following is the list of valid ACL rules. Certain rules are just
single words that are used in order to activate or remove a flag, or to
perform a given change to the user ACL. Other rules are char prefixes that
are concatenated with command or category names, key patterns, and
so forth.

Enable and disallow users:

* `on`: Enable the user: it is possible to authenticate as this user.
* `off`: Disallow the user: it's no longer possible to authenticate with this user; however, previously authenticated connections will still work. Note that if the default user is flagged as *off*, new connections will start as not authenticated and will require the user to send `AUTH` or `HELLO` with the AUTH option in order to authenticate in some way, regardless of the default user configuration.

Allow and disallow commands:

* `+<command>`: Add the command to the list of commands the user can call. Can be used with `|` for allowing subcommands (e.g "+config|get").
* `-<command>`: Remove the command to the list of commands the user can call. Starting Valkey 7.0, it can be used with `|` for blocking subcommands (e.g "-config|set"). Note that commands which do not require authentication cannot be removed, e.g. AUTH, HELLO, and RESET.
* `+@<category>`: Add all the commands in such category to be called by the user, with valid categories being like @admin, @set, @sortedset, ... and so forth, see the full list by calling the `ACL CAT` command. The special category @all means all the commands, both the ones currently present in the server, and the ones that will be loaded in the future via modules.
* `-@<category>`: Like `+@<category>` but removes the commands from the list of commands the client can call.
* `+<command>|first-arg`: Allow a specific first argument of an otherwise disabled command. It is only supported on commands with no sub-commands, and is not allowed as negative form like -SELECT|1, only additive starting with "+". This feature is deprecated and may be removed in the future.
* `allcommands`: Alias for +@all. Note that it implies the ability to execute all the future commands loaded via the modules system.
* `nocommands`: Alias for -@all.

Allow and disallow certain keys and key permissions:

* `~<pattern>`: Add a pattern of keys that can be mentioned as part of commands. For instance `~*` allows all the keys. The pattern is a glob-style pattern like the one of `KEYS`. It is possible to specify multiple patterns.
* `%R~<pattern>`: Add the specified read key pattern. This behaves similar to the regular key pattern but only grants permission to read from keys that match the given pattern. See [key permissions](#key-permissions) for more information.
* `%W~<pattern>`: Add the specified write key pattern. This behaves similar to the regular key pattern but only grants permission to write to keys that match the given pattern. See [key permissions](#key-permissions) for more information.
* `%RW~<pattern>`: Alias for `~<pattern>`.
* `allkeys`: Alias for `~*`.
* `resetkeys`: Flush the list of allowed keys patterns. For instance the ACL `~foo:* ~bar:* resetkeys ~objects:*`, will only allow the client to access keys that match the pattern `objects:*`.

Allow and disallow Pub/Sub channels:

* `&<pattern>`: Add a glob style pattern of Pub/Sub channels that can be accessed by the user. It is possible to specify multiple channel patterns. Note that pattern matching is done only for channels mentioned by `PUBLISH` and `SUBSCRIBE`, whereas `PSUBSCRIBE` requires a literal match between its channel patterns and those allowed for user.
* `allchannels`: Alias for `&*` that allows the user to access all Pub/Sub channels.
* `resetchannels`: Flush the list of allowed channel patterns and disconnect the user's Pub/Sub clients if these are no longer able to access their respective channels and/or channel patterns.

Allow and disallow logical databases:

* `db=<id>[,<id>...]`: Sets the specified database id(s) as the databases the user is allowed to access.
  Multiple ids are separated by commas, e.g. `db=0,1,2`; at least one id is required.
  Clears the `alldbs` flag and any previously configured database ids on the selector.
  See [database permissions](#database-permissions) for more information.
* `alldbs`: Allow the user to access all databases. This is the default for newly created selectors and is omitted from generated ACL strings.
* `resetdbs`: Flush the list of allowed databases and clear the `alldbs` flag. After `resetdbs`, the user (or selector) cannot access any database until additional `db=` rules or `alldbs` are added.

Configure valid passwords for the user:

* `><password>`: Add this password to the list of valid passwords for the user. For example `>mypass` will add "mypass" to the list of valid passwords.  This directive clears the *nopass* flag (see later). Every user can have any number of passwords.
* `<<password>`: Remove this password from the list of valid passwords. Emits an error in case the password you are trying to remove is actually not set.
* `#<hash>`: Add this SHA-256 hash value to the list of valid passwords for the user. This hash value will be compared to the hash of a password entered for an ACL user. This allows users to store hashes in the `acl.conf` file rather than storing cleartext passwords. Only SHA-256 hash values are accepted as the password hash must be 64 characters and only contain lowercase hexadecimal characters.
* `!<hash>`: Remove this hash value from the list of valid passwords. This is useful when you do not know the password specified by the hash value but would like to remove the password from the user.
* `nopass`: All the set passwords of the user are removed, and the user is flagged as requiring no password: it means that every password will work against this user. If this directive is used for the default user, every new connection will be immediately authenticated with the default user without any explicit AUTH command required. Note that the *resetpass* directive will clear this condition.
* `resetpass`: Flushes the list of allowed passwords and removes the *nopass* status. After *resetpass*, the user has no associated passwords and can only authenticate using client certificates, if `tls-auth-clients-user` is enabled.

*Note: if a user is not flagged with nopass and has no list of valid passwords, that user is impossible to authenticate via password. Such users can still be authenticated through mTLS certificate fields if `tls-auth-clients-user` is enabled.*

Configure selectors for the user:

* `(<rule list>)`: Create a new selector to match rules against. Selectors are evaluated after the user permissions, and are evaluated according to the order they are defined. If a command matches either the user permissions or any selector, it is allowed. See [selectors](#selectors) for more information.
* `clearselectors`: Delete all of the selectors attached to the user.

Assign roles to the user (Added in version 9.2):

* `role=<role>[,<role> ...]`: Assign the named roles to the user, replacing any role the user already had. At least one role has to be named, and every named role must already exist. See [roles](#roles) for more information.
* `resetroles`: Remove every role from the user.

Reset the user:

* `reset` Performs the following actions: resetpass, resetkeys, resetchannels, allchannels (if acl-pubsub-default is set), resetdbs, alldbs, off, clearselectors, -@all, resetroles. The user returns to the same state it had immediately after its creation.

## Create and edit user ACLs with the ACL SETUSER command

Users can be created and modified in two main ways:

1. Using the ACL command and its `ACL SETUSER` subcommand.
2. Modifying the server configuration, where users can be defined, and restarting the server. With an *external ACL file*, just call `ACL LOAD`.

In this section we'll learn how to define users using the `ACL` command.
With such knowledge, it will be trivial to do the same things via the
configuration files. Defining users in the configuration deserves its own
section and will be discussed later separately.

To start, try the simplest `ACL SETUSER` command call:

    > ACL SETUSER alice
    OK

The `ACL SETUSER` command takes the username and a list of ACL rules to apply
to the user. However the above example did not specify any rule at all.
This will just create the user if it did not exist, using the defaults for new
users. If the user already exists, the command above will do nothing at all.

Check the default user status:

    > ACL LIST
    1) "user alice off resetchannels -@all"
    2) "user default on nopass ~* &* +@all"

The new user "alice" is:

* In the off status, so `AUTH` will not work for the user "alice".
* The user also has no passwords set.
* Cannot access any command. Note that the user is created by default without the ability to access any command, so the `-@all` in the output above could be omitted; however, `ACL LIST` attempts to be explicit rather than implicit.
* There are no key patterns that the user can access.
* There are no Pub/Sub channels that the user can access.

Such user is completely useless. Let's try to define the user so that
it is active, has a password, and can access with only the `GET` command
to key names starting with the string "cached:".

    > ACL SETUSER alice on >p1pp0 ~cached:* +get
    OK

Now the user can do something, but will refuse to do other things:

    > AUTH alice p1pp0
    OK
    > GET foo
    (error) NOPERM this user has no permissions to access one of the keys used as arguments
    > GET cached:1234
    (nil)
    > SET cached:1234 zap
    (error) NOPERM this user has no permissions to run the 'set' command

Things are working as expected. In order to inspect the configuration of the
user alice (remember that user names are case sensitive), it is possible to
use an alternative to `ACL LIST` which is designed to be more suitable for
computers to read, while `ACL GETUSER` is more human readable.

    > ACL GETUSER alice
    1) "flags"
    2) 1) "on"
    3) "passwords"
    4) 1) "2d9c75..."
    5) "commands"
    6) "-@all +get"
    7) "keys"
    8) "~cached:*"
    9) "channels"
    10) ""
    11) "databases"
    12) "alldbs"
    13) "selectors"
    14) (empty array)

The `ACL GETUSER` returns a field-value array that describes the user in more parsable terms. The output includes the set of flags, a list of key patterns, passwords, and so forth. New fields may be added over time. For example, Valkey 9.1 added the `databases` field. The output is probably more readable if we use RESP3, so that it is returned as a map reply:

    > ACL GETUSER alice
    1# "flags" => 1~ "on"
    2# "passwords" => 1) "2d9c75273d72b32df726fb545c8a4edc719f0a95a6fd993950b10c474ad9c927"
    3# "commands" => "-@all +get"
    4# "keys" => "~cached:*"
    5# "channels" => ""
    6# "databases" => "alldbs"
    7# "selectors" => (empty array)

*Note: from now on, we'll continue using the Valkey default protocol, version 2*

Using another `ACL SETUSER` command (from a different user, because alice cannot run the `ACL` command), we can add multiple patterns to the user:

    > ACL SETUSER alice ~objects:* ~items:* ~public:*
    OK
    > ACL LIST
    1) "user alice on #2d9c75... ~cached:* ~objects:* ~items:* ~public:* resetchannels -@all +get"
    2) "user default on nopass ~* &* +@all"

The user representation in memory is now as we expect it to be.

## Multiple calls to ACL SETUSER

It is very important to understand what happens when `ACL SETUSER` is called
multiple times. What is critical to know is that every `ACL SETUSER` call will
NOT reset the user, but will just apply the ACL rules to the existing user.
The user is reset only if it was not known before. In that case, a brand new
user is created with zeroed-ACLs. The user cannot do anything, is
disallowed, has no passwords, and so forth. This is the best default for safety.

However later calls will just modify the user incrementally. For instance,
the following sequence:

    > ACL SETUSER myuser +set
    OK
    > ACL SETUSER myuser +get
    OK

Will result in myuser being able to call both `GET` and `SET`:

    > ACL LIST
    1) "user default on nopass ~* &* +@all"
    2) "user myuser off resetchannels -@all +get +set"

## Command categories

Setting user ACLs by specifying all the commands one after the other is
really annoying, so instead we do things like this:

    > ACL SETUSER antirez on +@all -@dangerous >42a979... ~*

By saying +@all and -@dangerous, we included all the commands and later removed
all the commands that are tagged as dangerous inside the Valkey command table.
Note that command categories **never include modules commands** with
the exception of +@all. If you say +@all, all the commands can be executed by
the user, even future commands loaded via the modules system. However if you
use the ACL rule +@read or any other, the modules commands are always
excluded. This is very important because you should just trust the Valkey
internal command table. Modules may expose dangerous things and in
the case of an ACL that is just additive, that is, in the form of `+@all -...`
You should be absolutely sure that you'll never include what you did not mean
to.

Note that `-@dangerous` does not remove the commands that change functions.
[`FUNCTION LOAD`](../commands/function-load.md), [`FUNCTION DELETE`](../commands/function-delete.md), [`FUNCTION FLUSH`](../commands/function-flush.md) and [`FUNCTION RESTORE`](../commands/function-restore.md) are in the `@write` and `@scripting` categories, and key patterns do not restrict them because they take no keys.
Function libraries are shared by all users, so a user who can run these commands can replace or delete the libraries loaded by other users.
A function runs with the permissions of the user who calls it, so a replaced function runs with the permissions of every user who calls it afterwards.
To keep users from changing each other's functions, remove the four subcommands explicitly (`-function|load -function|delete -function|flush -function|restore`), or list the commands they need one by one.
Removing `@scripting` also works, but it removes `FCALL`, `EVAL` and the rest of the scripting commands as well, so the user can no longer call functions or run scripts.
A command is allowed if the user's own rules, any of its [selectors](#selectors), or any of its [roles](#roles) allow it, so these commands have to be removed from each of them.
For example, `-function|load` in the rules of a user that holds the `writer` role shown in the [roles](#roles) section does not stop that user from running `FUNCTION LOAD`: remove the subcommands from the role itself.

The following is a list of command categories and their meanings:

* **admin** - Administrative commands. Normal applications will never need to use
  these. Includes `REPLICAOF`, `CONFIG`, `DEBUG`, `SAVE`, `MONITOR`, `ACL`, `SHUTDOWN`, etc.
* **bitmap** - Data type: bitmaps related.
* **blocking** - Potentially blocking the connection until released by another
  command.
* **connection** - Commands affecting the connection or other connections.
  This includes `AUTH`, `SELECT`, `COMMAND`, `CLIENT`, `ECHO`, `PING`, etc.
* **dangerous** - Potentially dangerous commands (each should be considered with care for
  various reasons). This includes `FLUSHALL`, `MIGRATE`, `RESTORE`, `SORT`, `KEYS`,
  `CLIENT`, `DEBUG`, `INFO`, `CONFIG`, `SAVE`, `REPLICAOF`, etc.
* **geo** - Data type: geospatial indexes related.
* **hash** - Data type: hashes related.
* **hyperloglog** - Data type: hyperloglog related.
* **fast** - Fast O(1) commands. May loop on the number of arguments, but not the
  number of elements in the key.
* **keyspace** - Writing or reading from keys, databases, or their metadata
  in a type agnostic way. Includes `DEL`, `RESTORE`, `DUMP`, `RENAME`, `EXISTS`, `DBSIZE`,
  `KEYS`, `EXPIRE`, `TTL`, `FLUSHALL`, etc. Commands that may modify the keyspace,
  key, or metadata will also have the `write` category. Commands that only read
  the keyspace, key, or metadata will have the `read` category.
* **list** - Data type: lists related.
* **pathhash** - Data type: Path Hash commands (since Valkey 9.2).
* **pubsub** - PubSub-related commands.
* **read** - Reading from keys (values or metadata). Most commands that don't
  interact with keys have neither `read` nor `write`. The exceptions are commands
  that act on the keyspace or other data shared by all users as a whole, such as
  `KEYS`, `SCAN` and `DBSIZE` in `read`, and `FLUSHALL`, `SWAPDB` and the `FUNCTION`
  subcommands described above in `write`.
* **scripting** - Scripting related.
* **set** - Data type: sets related.
* **sortedset** - Data type: sorted sets related.
* **slow** - All commands that are not `fast`.
* **stream** - Data type: streams related.
* **string** - Data type: strings related.
* **transaction** - `WATCH` / `MULTI` / `EXEC` related commands.
* **write** - Writing to keys (values or metadata).

Valkey can also show you a list of all categories and the exact commands each category includes using the Valkey `ACL CAT` command. It can be used in two forms:

    ACL CAT -- Will just list all the categories available
    ACL CAT <category-name> -- Will list all the commands inside the category

Examples:

     > ACL CAT
     1) "keyspace"
     2) "read"
     3) "write"
     4) "set"
     5) "sortedset"
     6) "list"
     7) "hash"
     8) "string"
     9) "bitmap"
    10) "hyperloglog"
    11) "geo"
    12) "stream"
    13) "pubsub"
    14) "admin"
    15) "fast"
    16) "slow"
    17) "blocking"
    18) "dangerous"
    19) "connection"
    20) "transaction"
    21) "scripting"
    22) "pathhash"

Use `ACL CAT geo` to see which commands are in the *geo* category:

     > ACL CAT geo
     1) "geohash"
     2) "georadius_ro"
     3) "georadiusbymember"
     4) "geopos"
     5) "geoadd"
     6) "georadiusbymember_ro"
     7) "geodist"
     8) "georadius"
     9) "geosearch"
    10) "geosearchstore"

Note that commands may be part of multiple categories. For example, an
ACL rule like `+@geo -@read` will result in certain geo commands to be
excluded because they are read-only commands.

## Allow/block subcommands

Subcommands can be allowed/blocked just like other
commands (by using the separator `|` between the command and subcommand, for
example: `+config|get` or `-config|set`)

That is true for all commands except DEBUG. In order to allow/block specific DEBUG subcommands, see the next section.

## Allow the first-arg of a blocked command

**Note: This feature is deprecated and may be removed in the future.**

Sometimes the ability to exclude or include a command or a subcommand as a whole is not enough.
Many deployments may not be happy providing the ability to execute a `SELECT` for any DB, but may
still want to be able to run `SELECT 0`.
Database permissions are the preferred way to restrict which databases a user
can access; see [database permissions](#database-permissions).

For versions without database permissions, we could alter the ACL of a user in the following way:

    ACL SETUSER myuser -select +select|0

First, remove the `SELECT` command and then add the allowed
first-arg. Note that **it is not possible to do the reverse** since first-args
can be only added, not excluded. It is safer to specify all the first-args
that are valid for some user since it is possible that
new first-args may be added in the future.

Another example:

    ACL SETUSER myuser -debug +debug|digest

Note that first-arg matching may add some performance penalty; however, it is hard to measure even with synthetic benchmarks. The
additional CPU cost is only paid when such commands are called, and not when
other commands are called.

It is possible to use this mechanism in order to allow subcommands in Valkey
versions prior to 7.0 (see above section).

## +@all VS -@all

In the previous section, it was observed how it is possible to define command
ACLs based on adding/removing single commands.

## Selectors

Valkey supports adding multiple sets of rules that are evaluated independently of each other.
These secondary sets of permissions are called selectors and added by wrapping a set of rules within parentheses.
In order to execute a command, either the root permissions (rules defined outside of parenthesis) or any of the selectors (rules defined inside parenthesis) must match the given command.
Internally, the root permissions are checked first followed by selectors in the order they were added.

For example, consider a user with the ACL rules `+GET ~key1 (+SET ~key2)`.
This user is able to execute `GET key1` and `SET key2 hello`, but not `GET key2` or `SET key1 world`.

Unlike the user's root permissions, selectors cannot be modified after they are added.
Instead, selectors can be removed with the `clearselectors` keyword, which removes all of the added selectors.
Note that `clearselectors` does not remove the root permissions.

## Roles

Starting with Valkey 9.2, permissions can be defined once in a named _role_ and assigned to any number of users, instead of being repeated in every user.
A role holds the same kind of permissions a user does: commands, key patterns, channel patterns, databases and selectors.
Roles are created and modified with [`ACL SETROLE`](../commands/acl-setrole.md), which accepts the same rules as [`ACL SETUSER`](../commands/acl-setuser.md) except for the ones that only make sense for a user: `on`, `off`, `reset`, the password rules, `role=` and `resetroles`.
Roles are assigned to a user with the `role=` rule, and removed with `resetroles`:

    > ACL SETROLE reader ~app:* +@read
    OK
    > ACL SETROLE writer ~app:* +@write
    OK
    > ACL SETUSER alice on >alicepass role=reader
    OK
    > ACL SETUSER bob on >bobpass role=reader,writer
    OK
    > ACL DRYRUN alice SET app:1 x
    "User alice has no permissions to run the 'set' command"
    > ACL DRYRUN bob SET app:1 x
    OK

The `role=` rule replaces the whole set of roles held by the user, so `ACL SETUSER bob role=writer` leaves bob with the writer role only.

A user's own permissions and the permissions of each of its roles are evaluated independently, and a command is allowed if any of them allows it, in the same way [selectors](#selectors) work.
The user's own permissions are checked first, followed by the roles in the order they were assigned.
This means a user can be granted permissions on top of a role, but cannot be restricted below what a role grants.

Other things to know about roles:

* Changes to a role with [`ACL SETROLE`](../commands/acl-setrole.md) take effect immediately for every user holding it. Pub/Sub clients of those users that lose access to their channels are disconnected.
* Key patterns only restrict commands that access keys. For example, the `writer` role above also allows [`FUNCTION LOAD`](../commands/function-load.md) and the other commands that change function libraries shared by all users, because they are in `@write`. To exclude them, remove them in the role itself, since a user's own rules cannot restrict what a role grants. See [command categories](#command-categories).
* Roles cannot be nested, cannot have passwords, and cannot be authenticated against.
* A role cannot be deleted with [`ACL DELROLE`](../commands/acl-delrole.md) while it is assigned to a user. [`ACL GETROLE`](../commands/acl-getrole.md) lists the users holding a role.
* [`ACL ROLES`](../commands/acl-roles.md) lists the role names, [`ACL USERS`](../commands/acl-users.md) lists only the users. [`ACL LIST`](../commands/acl-list.md) reports both, with the `role` lines listed before the `user` lines.
* [`ACL GETUSER`](../commands/acl-getuser.md) reports the roles held by a user in the `roles` field, but the other fields only describe the user's own rules. Use [`ACL DRYRUN`](../commands/acl-dryrun.md) to check the effective permissions of a user.
* Role names are case sensitive and may contain any printable ASCII character except for spaces, commas, quotes and backslashes. Roles have their own namespace, so a role may share its name with a user, a command, or a category.

**Note:** like a new user, a new role starts with access to all databases (`alldbs`, see [database permissions](#database-permissions)), and to all Pub/Sub channels if `acl-pubsub-default` is set to `allchannels`.
Since permissions are combined with OR logic, such a role grants all databases (and channels) to its users, even to a user restricted with `resetdbs`, `db=<id>` or `resetchannels`.
To limit what a role grants, restrict the role itself, for example:

    > ACL SETROLE reader ~app:* +@read db=0 resetchannels
    OK

## Key permissions

key patterns can also be used to define how a command is able to touch a key.
This is achieved through rules that define key permissions.
The key permission rules take the form of `%(<permission>)~<pattern>`.
Permissions are defined as individual characters that map to the following key permissions:

* W (Write): The data stored within the key may be updated or deleted.
* R (Read): User supplied data from the key is processed, copied or returned. Note that this does not include metadata such as size information (example `STRLEN`), type information (example `TYPE`) or information about whether a value exists within a collection (example `SISMEMBER`).

Permissions can be composed together by specifying multiple characters.
Specifying the permission as 'RW' is considered full access and is analogous to just passing in `~<pattern>`.

For a concrete example, consider a user with ACL rules `+@all ~app1:* (+@read ~app2:*)`.
This user has full access on `app1:*` and readonly access on `app2:*`.
However, some commands support reading data from one key, doing some transformation, and storing it into another key.
One such command is the `COPY` command, which copies the data from the source key into the destination key.
The example set of ACL rules is unable to handle a request copying data from `app2:user` into `app1:user`, since neither the root permission nor the selector fully matches the command.
However, using key selectors you can define a set of ACL rules that can handle this request `+@all ~app1:* %R~app2:*`.
The first pattern is able to match `app1:user` and the second pattern is able to match `app2:user`.

Which type of permission is required for a command is documented through [key specifications](key-specs.md#logical-operation-flags).
The type of permission is based off the keys logical operation flags.
The insert, update, and delete flags map to the write key permission.
The access flag maps to the read key permission.
If the key has no logical operation flags, such as `EXISTS`, the user still needs either key read or key write permissions to execute the command.

Note: Side channels to accessing user data are ignored when it comes to evaluating whether read permissions are required to execute a command.
This means that some write commands that return metadata about the modified key only require write permission on the key to execute.
For example, consider the following two commands:

* `LPUSH key1 data`: modifies "key1" but only returns metadata about it, the size of the list after the push, so the command only requires write permission on "key1" to execute.
* `LPOP key2`: modifies "key2" but also returns data from it, the left most item in the list, so the command requires both read and write permission on "key2" to execute.

If an application needs to make sure no data is accessed from a key, including side channels, it's recommended to not provide any access to the key.

## Database permissions

In addition to commands, keys, and Pub/Sub channels, ACL rules can restrict
which databases (see [`SELECT`](../commands/select.md)) a user is
allowed to access. By default a newly created selector has the `alldbs` flag
set, meaning the user can use any database. A `db=<id>[,<id>...]` rule
restricts the selector to only the listed databases.

The default scope for database permissions is `alldbs`. The following rules
control database access:

* `db=<id>[,<id>...]`: Allow access only to the listed database ids.
  At least one id is required.
  This replaces any previously configured database ids and clears `alldbs`.
* `alldbs`: Allow access to every database (default for new selectors).
* `resetdbs`: Remove every database from the allowed list and clear `alldbs`.

For example, to create a user that may only operate on databases 0 and 1:

```
> ACL SETUSER alice on +@all ~* db=0,1 nopass
OK
> ACL LIST
1) "user alice on nopass ~* resetchannels db=0,1 +@all"
2) "user default on nopass ~* &* +@all"
```

A later `db=` rule replaces the previous database list:

```
> ACL SETUSER alice db=2,3
OK
> ACL LIST
1) "user alice on nopass ~* resetchannels db=2,3 +@all"
2) "user default on nopass ~* &* +@all"
```

Use `resetdbs` to remove database access from an existing user:

```
> ACL SETUSER alice resetdbs
OK
> ACL LIST
1) "user alice on nopass ~* resetchannels resetdbs +@all"
2) "user default on nopass ~* &* +@all"
```

Database permissions can also be combined with [selectors](#selectors) so that
different rule sets apply to different databases:

```
> ACL SETUSER bob on nopass (db=0,1 +@write +select ~*) (db=2,3 +@read +select ~*)
OK
> ACL LIST
1) "user bob on nopass resetchannels -@all (~* resetchannels db=0,1 -@all +@write +select) (~* resetchannels db=2,3 -@all +@read +select)"
2) "user default on nopass ~* &* +@all"
```

The `ACL LIST` output shows three sets of permissions for `bob`: the root
permissions (`-@all`, with implicit `alldbs`) and two selectors, one for each
parenthesized rule set. A command is allowed when the root permissions or any selector matches it.
See [selectors](#selectors) for more information.

### How database permissions are evaluated

When a command is executed, the user must have access both to the command
itself and to every database the command touches. Two groups of commands
are checked specifically against the database list:

Commands that explicitly reference a database id in their arguments require
the user to have access to that id:

* [`SELECT`](../commands/select.md) - target database id.
* [`SWAPDB`](../commands/swapdb.md) - both database ids.
* [`MOVE`](../commands/move.md) - destination database id, and the source
  database which is the currently selected database.
* [`COPY`](../commands/copy.md) - the destination database id when the `DB`
  option is used.

Commands that do not specify a database id but operate across the entire
keyspace require the user to have `alldbs`:

* [`FLUSHALL`](../commands/flushall.md)
* [`CLUSTER CANCELSLOTMIGRATIONS`](../commands/cluster-cancelslotmigrations.md)
* [`CLUSTER MIGRATESLOTS`](../commands/cluster-migrateslots.md)
* [`CLIENT TRACKING`](../commands/client-tracking.md) - when tracking is
  enabled with the `BCAST` option, since invalidation messages then name the
  keys modified in any database. A connection already tracking in this mode
  is disconnected, before it is sent another invalidation message, once its
  user is no longer allowed to enable it.

When access is denied because of database permissions, the server replies with
a `NOPERM` error mentioning the database, and the event is recorded in
[`ACL LOG`](../commands/acl-log.md) with the reason `database`.

### Connection establishment

Authentication and authorization are decoupled from the currently selected
database. New client connections are placed in database 0 by default, even if
the authenticated user is not allowed to access database 0. This lets a client
authenticate first and then issue [`SELECT`](../commands/select.md) (or any
command that does not access the keyspace) to switch to a database the user is
allowed to use.

## How passwords are stored internally

Valkey internally stores passwords hashed with SHA256. If you set a password
and check the output of `ACL LIST` or `ACL GETUSER`, you'll see a long hex
string that looks pseudo random. Here is an example, because in the previous
examples, for the sake of brevity, the long hex string was trimmed:

    > ACL GETUSER default
    1) "flags"
    2) 1) "on"
    3) "passwords"
    4) 1) "2d9c75273d72b32df726fb545c8a4edc719f0a95a6fd993950b10c474ad9c927"
    5) "commands"
    6) "+@all"
    7) "keys"
    8) "~*"
    9) "channels"
    10) "&*"
    11) "selectors"
    12) (empty array)

Using SHA256 provides the ability to avoid storing the password in clear text
while still allowing for a very fast `AUTH` command, which is a very important
feature of Valkey and is coherent with what clients expect from Valkey.

However ACL *passwords* are not really passwords. They are shared secrets
between the server and the client, because the password is
not an authentication token used by a human being. For instance:

* There are no length limits, the password will just be memorized in some client software. There is no human that needs to recall a password in this context.
* The ACL password does not protect any other thing. For example, it will never be the password for some email account.
* Often when you are able to access the hashed password itself, by having full access to the Valkey commands of a given server, or corrupting the system itself, you already have access to what the password is protecting: the Valkey instance stability and the data it contains.

For this reason, slowing down the password authentication, in order to use an
algorithm that uses time and space to make password cracking hard,
is a very poor choice. What we suggest instead is to generate strong
passwords, so that nobody will be able to crack it using a
dictionary or a brute force attack even if they have the hash. To do so, there is a special ACL
command `ACL GENPASS` that generates passwords using the system cryptographic pseudorandom
generator:

    > ACL GENPASS
    "dd721260bfe1b3d9601e7fbab36de6d04e2e67b0ef1c53de59d45950db0dd3cc"

The command outputs a 32-byte (256-bit) pseudorandom string converted to a
64-byte alphanumerical string. This is long enough to avoid attacks and short
enough to be easy to manage, cut & paste, store, and so forth. This is what
you should use in order to generate Valkey passwords.

## Use an external ACL file

There are two ways to store users inside the Valkey configuration:

1. Users can be specified directly inside the `valkey.conf` file.
2. It is possible to specify an external ACL file.

The two methods are *mutually incompatible*, so Valkey will ask you to use one
or the other. Specifying users inside `valkey.conf` is
good for simple use cases. When there are multiple users to define, in a
complex environment, we recommend you use the ACL file instead.

The format used inside `valkey.conf` and in the external ACL file is exactly
the same, so it is trivial to switch from one to the other, and is
the following:

    user <username> ... acl rules ...

For instance:

    user worker +@list +@connection ~jobs:* on >ffa9203c493aa99

[Roles](#roles) are defined in the same way, using the `role` keyword:

    role <rolename> ... acl rules ...

For instance:

    role jobs +@list ~jobs:*
    user worker +@connection on >ffa9203c493aa99 role=jobs

Roles are loaded before users, so the `role` and `user` lines may appear in
any order. `ACL SAVE` writes the roles before the users.

When you want to use an external ACL file, you are required to specify
the configuration directive called `aclfile`, like this:

    aclfile /etc/valkey/users.acl

When you are just specifying a few users directly inside the `valkey.conf`
file, you can use `CONFIG REWRITE` in order to store the new user configuration
inside the file by rewriting it.

The external ACL file however is more powerful. You can do the following:

* Use `ACL LOAD` if you modified the ACL file manually and you want Valkey to reload the new configuration. Note that this command is able to load the file *only if all the users are correctly specified*. Otherwise, an error is reported to the user, and the old configuration will remain valid.
* Use `ACL SAVE` to save the current ACL configuration to the ACL file.

Note that `CONFIG REWRITE` does not also trigger `ACL SAVE`. When you use
an ACL file, the configuration and the ACLs are handled separately.

## ACL rules for Sentinel and Replicas

In case you don't want to provide Valkey replicas and Valkey Sentinel instances
full access to your Valkey instances, the following is the set of commands
that must be allowed in order for everything to work correctly.

For Sentinel, allow the user to access the following commands both in the primary and replica instances:

* AUTH, CLIENT, SUBSCRIBE, SCRIPT, PUBLISH, PING, INFO, MULTI, SLAVEOF, CONFIG, CLIENT, EXEC.

Sentinel does not need to access any key in the database but does use Pub/Sub, so the ACL rule would be the following (note: `AUTH` is not needed since it is always allowed):

    ACL SETUSER sentinel-user on >somepassword allchannels +multi +slaveof +ping +exec +subscribe +config|rewrite +role +publish +info +client|setname +client|kill +script|kill

Valkey replicas require the following commands to be allowed on the primary instance:

* SYNC, PSYNC, REPLCONF, PING

Although `SYNC` is deprecated, it is still used in dual-channel replication when the RDB channel requests a full resynchronization. `PSYNC` is the preferred command for other replication scenarios.

For cluster deployments, Valkey 9.0 introduces the Atomic Slot Migration feature, which requires additional permissions:

* CLUSTER SYNCSLOTS, @write, SELECT

Since `@write` also includes dangerous commands such as `FLUSHALL` and `FLUSHDB`, you will need to exclude them.
This translate to the following rules:

    ACL setuser replica-user on >somepassword +@write ~* -@dangerous +ping +select +sync +psync +replconf +cluster|syncslots -flushall -flushdb -restore -restore-asking

Note that you don't need to configure the replicas to allow the primary to be able to execute any set of commands. The primary is always authenticated as the root user from the point of view of replicas.
