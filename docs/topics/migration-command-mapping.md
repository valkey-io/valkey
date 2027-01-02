---
title: Command mapping
description: Commands from other RESP-compatible servers and their Valkey equivalents
---

This page lists commands that some source servers provide and Valkey doesn't, with the Valkey command to use instead.
If your application or its scripts call one of these commands, change the call before you switch clients to Valkey.
To find the commands your application calls, see [Prepare the source server](migration-prepare.md).

The list was built by comparing the `COMMAND` output of several source servers with Valkey 9.2.1.
Each row was tested on a source server that has the command and on Valkey.
A command that isn't listed here either exists in Valkey or hasn't been tested yet.

The tables use these columns:

* **Source command**: the command your application calls today.
* **Valkey command**: the command to call on Valkey.
* **Since**: the first Valkey version that has the Valkey command.
* **Differences**: what changes in the arguments or the reply.

## Expiration

| Source command | Valkey command | Since | Differences |
|----------------|----------------|-------|-------------|
| `FIELDEXPIRE key seconds field` | `HEXPIRE key seconds FIELDS 1 field` | 9.0.0 | Valkey takes a field count and can expire several fields at once. It replies with an array, one result per field. |
| `FIELDTTL key field` | `HTTL key FIELDS 1 field` | 9.0.0 | Valkey replies with an array, one TTL per field. |
| `EXPIREMEMBER key field seconds`, on a hash | `HEXPIRE key seconds FIELDS 1 field` | 9.0.0 | As for `FIELDEXPIRE`. On a set or sorted set, there is no equivalent; see [No Valkey equivalent](#no-valkey-equivalent). |
| `HSETEXPIRE key seconds field value` | `HSET key field value` and `EXPIRE key seconds`, in a `MULTI` transaction | All versions | The source command sets the TTL of the whole key, not of the field. To expire only the field, use `HSETEX`, since 9.0.0. |

## Conditional writes

| Source command | Valkey command | Since | Differences |
|----------------|----------------|-------|-------------|
| `CAS key expected new` | `SET key new IFEQ expected` | 8.1.0 | The source command replies `1` on success. `SET` replies `OK` on success and nil if the value didn't match. |
| `CAD key expected` | `DELIFEQ key expected` | 9.0.0 | Both reply `1` if the key was deleted and `0` otherwise. |

## Strings

| Source command | Valkey command | Since | Differences |
|----------------|----------------|-------|-------------|
| `STRALGO LCS KEYS key1 key2` | `LCS key1 key2` | 7.0.0 | Same reply. `LCS` takes key names only; to compare literal strings, store them in keys first. |

## Modules and extended data types

These commands come from modules.
The `valkey/valkey-bundle` container image loads Valkey modules for some of them.
Module data might not be portable between servers even when the command names match; test with a copy of your data.

| Source commands | Valkey | Notes |
|-----------------|--------|-------|
| `JSON.*` | JSON module, in `valkey/valkey-bundle` | Check each command your application uses with `COMMAND INFO`. |
| `BF.*` | Bloom filter module, in `valkey/valkey-bundle` | Check each command your application uses with `COMMAND INFO`. |
| `FT.*` | Search module, in `valkey/valkey-bundle` | `FT.CREATE` and `FT.SEARCH` exist. Check every other `FT.*` command your application uses. |
| `TS.*`, `CF.*`, `CMS.*`, `TOPK.*`, `TDIGEST.*` | No equivalent in `valkey/valkey-bundle` 9.2.0 | Keep this data on the source server, or move it to another store. |
| `VADD`, `VSIM`, and other vector set commands | No equivalent | For vector similarity search, see the search module. |

## No Valkey equivalent

| Source command | What it does | Workaround on Valkey |
|----------------|--------------|----------------------|
| `SEXPIRE`, `SPEXPIRE`, `SEXPIREAT`, `SPERSIST`, `STTL` and related | Expire individual set members | Store each member as its own key with a TTL, or as a hash field with `HEXPIRE`. |
| `ZEXPIRE`, `ZPEXPIRE`, `ZEXPIREAT`, `ZPERSIST`, `ZTTL` and related | Expire individual sorted set members | Store the expiration time as a second score in another sorted set, and remove expired members from the application. |
| `EXPIREMEMBER`, on a set or sorted set | Expire one member | As above. |
| `SUNIONCARD numkeys key [key ...]` | Count the members of a union | `SUNIONSTORE` into a temporary key, `SCARD` it, then delete it. |
| `SDIFFCARD numkeys key [key ...]` | Count the members of a difference | `SDIFFSTORE` into a temporary key, `SCARD` it, then delete it. |
| `SETIFMATCH`, `GETWITHETAG`, `SETWITHETAG` | Writes conditional on a version tag | Compare the value instead, with `SET ... IFEQ`, or keep a version field and check it in a Lua script. |
| `SETIFGREATER`, `DELIFGREATER` | Writes conditional on a higher version tag | A Lua script that reads, compares, and writes. |
| `DIGEST key` | Return a hash of the value | Read the value and hash it in the application. |
