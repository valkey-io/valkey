# Append Only File (AOF) Metadata Header Specification

This document defines the specification for the metadata header in Valkey's Append Only File (AOF). The header carries block-level metadata for AOF integrity verification (`len`, `checksum`) and optional block timestamps (`ts`) in replication-aligned mode.

---

## 1. Format Rationale: Text vs. Base64

To store metadata in the AOF, we propose the header to be formatted as an AOF annotation for backwards compatibility (starting with `#` and ending with `\r\n`). 

### Ruling out Raw Binary
A raw binary format is ruled out immediately due to backward incompatibility and parsing constraints. Raw binary payloads can naturally contain null bytes (`\0`) or carriage return/line feed sequences (`\r\n`), which would prematurely terminate or corrupt the annotation line when parsed using standard line-oriented functions (like `fgets`) in the AOF loader.

Therefore, the realistic choice is between **Structured Text** and **Base64-Encoded Binary**.

### Size Comparison (Expected Overhead)

To evaluate the size impact, we compare the overhead of storing metadata fields (length, optional timestamp, and checksum) across different formats:

1. **Text Format (Key-Value)**:
   - Example: `#HDR:v1;len:123456;ts:1700000000;checksum:12345678901234567890;\r\n`
   - Estimated size: **~40 to 65 bytes** depending on which optional fields are present.

2. **Base64-Encoded Binary**:
   - Encoding the binary payload of size `N` bytes: `ceil(N / 3) * 4` characters.
   - Adding prefix/suffix: `#HDR:v1;<base64_payload>\r\n` -> **~26 to 42 bytes** depending on present fields.

### Trade-off Analysis (Text vs. Base64)

| Metric | Text Format (Key-Value) | Base64-Encoded Binary |
| :--- | :--- | :--- |
| **Size Overhead** | Moderate (~40B - 65B) | Low (~26B - 42B) |
| **Human Readable** | Yes | No |
| **Extensibility** | Very High (Trivial to append fields) | Medium (Requires serialization like TLV) |

### Key Design Decisions for Choosing Text:

- **Readability**: Storing metadata in text preserves the ability to inspect, debug, and manually repair AOF files using standard command-line tools (e.g., `grep`, `tail`, `vi`). A Base64 blob is opaque and requires external decoding tools.
- **Extensibility**: Text-based key-value pairs are trivially extensible. New fields can be appended (`key:value;`), and older parsers will naturally ignore them. Base64 requires packing/unpacking logic (like TLV) to allow older parsers to skip unknown fields.
- **Amortized Overhead**: Because headers are written once per AOF flush cycle (grouping all commands currently buffered in `server.aof_buf`) and not per individual command, the overhead is amortized. Under high write throughput, the average byte overhead per command is negligible. With one small command per flush (for example, a single client), the headers can almost double the AOF size.

---

## 2. Formal Grammar (ABNF)

The AOF metadata header MUST conform to the following Augmented Backus-Naur Form (ABNF) grammar (RFC 5234):

```abnf
AOF-HEADER      = "#HDR:" VERSION ";" 1*FIELD CRLF
VERSION         = "v1"
FIELD           = LEN-FIELD / CHECKSUM-FIELD / OTHER-FIELD
LEN-FIELD       = "len:" BLOCK-LEN ";"
CHECKSUM-FIELD  = "checksum:" CHECKSUM ";"
OTHER-FIELD     = FIELD-KEY ":" FIELD-VALUE ";"
BLOCK-LEN       = "0" / (%x31-39 *DIGIT) ; Length of the following RESP command block in bytes, without leading zeros
CHECKSUM        = 1*DIGIT ; CRC64 checksum represented as decimal
FIELD-KEY       = "ts" / 1*KEY-CHAR
FIELD-VALUE     = *VALUE-CHAR
KEY-CHAR        = %x21-39 / %x3C-7E ; Printable, except ":" and ";"
VALUE-CHAR      = %x21-3A / %x3C-7E ; Printable, except ";"
CRLF            = %x0D %x0A ; \r\n
```

### Grammar Constraints:
1. **Required `len`**: The `len` field is **required** and MUST appear exactly once.
2. **Optional `checksum`**: The `checksum` field MUST appear at most once.
3. **Optional `ts`**: The `ts` field MUST appear at most once.
4. **Field Order**: Fields MAY appear in any order.
5. **Decimal Representation**: Values for `len`, `checksum`, and `ts` MUST be represented as decimal integers without a sign. `len` and `ts` MUST have no leading zeros and fit in a signed 64-bit integer; `checksum` MUST fit in an unsigned 64-bit integer.
6. **Maximum Length**: The header line, including its CRLF, MUST NOT exceed 1023 bytes.

---

## 3. Well-Known Fields

| Field Name | Type | Description |
| :--- | :--- | :--- |
| `len` | Decimal Integer | **Required.** The number of bytes in the block, starting right after the header's CRLF. |
| `checksum` | Decimal Integer | **Required in files written with integrity.** The running CRC64 at the end of the block, see section 4. |
| `ts` | Decimal Integer | **Optional.** Unix timestamp (seconds) recorded at most once per second with replication alignment active when `aof-timestamp-enabled yes` and `aof-integrity-check yes`, so timestamps stay outside the raw replication stream payload. |

### Header Variants based on Server State:

- **AOF Integrity Enabled (`aof-integrity-check yes`)**:
  Requires `len` and `checksum`, with optional `ts` when replication alignment and `aof-timestamp-enabled` are active.
  ```text
  #HDR:v1;len:45;checksum:1234567890123456789;
  #HDR:v1;len:45;ts:1700000000;checksum:1234567890123456789;
  ```

- **AOF Integrity Disabled (`aof-integrity-check no`)**:
  No `#HDR:v1` headers are written. Snapshot and incremental file positions are described in section 6.

---

## 4. Checksum Calculation Semantics

If the `checksum` field is present, its value is calculated as follows:

1. **Scope**: The checksum is a continuous CRC64 of the stream.
2. **Coverage**: The checksum covers every byte of its block, the header line and the payload (of length specified by `len`), except the checksum value itself. It's calculated as if the value were empty.
   - Specifically, for the header: `#HDR:v1;len:45;ts:1700000000;checksum:12345;\r\n`
   - The checksummed header string is: `#HDR:v1;len:45;ts:1700000000;checksum:;\r\n`
3. **Validation**: The loader calculates `CRC64(PreviousChecksum, HeaderString + PayloadData)` and compares it to the parsed `checksum` value.
4. **Chain**: `PreviousChecksum` is the `checksum` of the previous block. The chain continues across INCR files and AOF rewrites: the first block of an INCR file continues from the end of the INCR file before it. The first INCR file after a base continues from the checksum recorded for the base. The chain restarts from 0 after a file written without integrity, or after a base without a recorded checksum.

---

## 5. Integrity Files

Integrity is a property of each AOF file, recorded in the manifest.

- **INCR files**: An INCR file written with integrity has a header before its first command, and before every block after it. Every command lies entirely inside one block.
- **RESP base files**: A RESP base file written with integrity ends with a `#CRC:<crc64>\r\n` line, holding the CRC64 (starting from 0, decimal) of every byte before that line. Nothing follows it.
- **RDB base files**: They are protected by the RDB checksum, which is written and verified even if `rdbchecksum` is disabled. Nothing follows the RDB.
- **Manifest keys**: A file line can have `integrity 1`, for a file written with integrity. The base line can also have `checksum <n>`: the running checksum when the rewrite that created it started, which the first INCR file continues from, since the base's content isn't part of the chain.
- **Manifest checksum**: If any file line has `integrity 1` or a `checksum`, the manifest ends with a `# manifest-checksum: <n>` line, holding the CRC64 (starting from 0, decimal) of all the bytes before that line, line terminators included. Nothing follows it.
- **Loading**: Files are only verified when `aof-integrity-check` is enabled. Otherwise, headers are skipped like other annotations (except `valkey-check-aof --truncate-to-timestamp`, which still honors `ts`). Since the end of the last INCR file isn't verified, it's no longer treated as an integrity file. With `aof-load-truncated yes`, an integrity file is only truncated at the end of a verified block, when the block after it is incomplete, and only if it's the last file. A last block whose `len` was corrupted to a larger value can't be told apart from a torn write, so it's truncated too. A checksum mismatch is an error, and so is an empty base written with integrity.

---

## 6. Replication Alignment

### Snapshot position

The BASE describes the dataset at the time of the snapshot. Its replication position is independent of the number of bytes used to encode the snapshot. RDB bases use the existing `repl-id`, `repl-offset` and `repl-stream-db` AUX fields. With `aof-replication-alignment yes`, a RESP base with a known replication position ends with one annotation:

```text
#REPL:v1;id:<40hex>;offset:<offset>;db:<db>;\r\n
```

The fields are in the order shown. The offset and database are non-negative decimal integers in the signed 64-bit and 32-bit ranges, respectively. Only the optional final `#CRC:` line can follow the annotation, and its checksum covers the annotation too. Missing, duplicate, malformed or misplaced metadata does not establish a replication position. Repairing a shortened snapshot never regenerates its position. BASE manifest entries have no replication fields.

### Incremental files

An aligned INCR starts immediately after the offset in its manifest entry:

```text
repl-aligned 1 repl-id <40hex> repl-offset <offset> repl-stream-db <db>
```

The loader starts in the recorded database. It counts RESP bytes, including replica-only commands (`PING`, `PUBLISH`, `SPUBLISH`, `REPLCONF GETACK`, `CLUSTER SETSLOT` and `CLUSTER FAILOVER`) that it skips during replay. Annotations do not count. An empty aligned INCR may be reused on restart with a new ID and database.

On suspension, the server removes the ID and offset in place but retains `repl-aligned 1` and `repl-stream-db` for replay. A gap, an unaligned segment or a missing snapshot position prevents a later INCR from restoring the offset. An empty ordinary INCR immediately after a snapshot preserves that snapshot's position if it is the last file.

To resume, a primary captures the stream in the new INCR starting at the rewrite fork. It publishes the ID and offset only together with the replacement BASE, and only if capture was uninterrupted. An interrupted or failed rewrite cannot make an earlier gap disappear.

- **Point-in-time truncation**: When only empty INCRs follow the target file, `valkey-check-aof --truncate-to-timestamp` removes their entries from the manifest before truncation and unlinks those files afterward.
- **Manifest publication fail-stop**: When publishing a manifest that changes the active AOF file set (INCR rotation, rewrite completion, or sync-RDB adoption), a directory fsync failure after `rename()` exits immediately rather than rolling back and unlinking the newly published files, preserving both old and new manifests' file sets on disk.
- **Timestamps**: When `aof-timestamp-enabled yes` with replication alignment active, `#TS:<unixtime>\r\n` is emitted at most once per second between flushes when `aof-integrity-check no`, or via the header `ts:` field when `aof-integrity-check yes`.

---

## 7. Versioning and Extensibility

- **Versioning**: The version token (e.g., `v1`) defines the strict grammar. A loader skips a header with an unknown version like any other annotation.
- **Extensibility**: Within a version (e.g., `v1`), the parser MUST ignore any unrecognized fields, ensuring forward compatibility.

---

## 8. Alternatives Considered: Base64-Encoded Packed Binary

We considered using a packed binary layout encoded in Base64 for maximum storage efficiency.

### How it would work:
1. **Binary Payload**: Consists of a 1-byte presence bitmask followed by only the active fields appended back-to-back in big-endian format.
   - Bit 0: `len` (4B)
   - Bit 1: `checksum` (8B)
   - Bit 2: `ts` (8B)
2. **Base64 Encoding**: The binary payload is encoded to Base64 to make it safe for AOF annotations (e.g., `#HDR:v1:AwAAAA0R2zREVVZndw==\r\n`).
3. **Extensibility**: Older parsers read the bitmask and unpack only the fields they know, ignoring any trailing bytes in the decoded buffer (which would contain newer fields).

### Trade-off Evaluation:
* **Pros**: 
  - **High Storage Efficiency**: Reduces header size by ~40% to 50% depending on the active fields.
* **Cons**:
  - **Loss of Readability**: The header becomes opaque. Administrators cannot easily inspect block lengths, timestamps, or checksums by simply reading the AOF file.
  - **Parsing Complexity**: Requires a Base64 decoder and bit-shifting logic in the critical path of AOF loading.
  - **Inconsistency**: If storage efficiency were the primary goal, the entire AOF format (which is verbose RESP text) would need to be optimized (e.g., to a binary AOF format). Optimizing only the header while keeping the rest of the file in RESP text yields diminishing returns and introduces inconsistency.
