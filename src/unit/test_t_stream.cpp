/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <cstring>

extern "C" {
#include "listpack.h"
#include "server.h"
#include "stream.h"
}

/* Mirrors of the record flags private to t_stream.c. */
#define TEST_STREAM_ITEM_FLAG_DELETED (1 << 0)
#define TEST_STREAM_ITEM_FLAG_SAMEFIELDS (1 << 1)

/* Build a structurally valid stream listpack holding two same-fields records.
 * The declared header counts and the per-record deleted flags are supplied
 * separately so a caller can describe a header whose live/deleted split
 * disagrees with the records that actually follow. */
static unsigned char *buildTwoRecordStreamListpack(long long declared_live,
                                                   long long declared_deleted,
                                                   int first_deleted,
                                                   int second_deleted) {
    unsigned char *lp = lpNew(0);

    /* Primary entry: count, deleted, num-primary-fields, field, terminator. */
    lp = lpAppendInteger(lp, declared_live);
    lp = lpAppendInteger(lp, declared_deleted);
    lp = lpAppendInteger(lp, 1);
    lp = lpAppend(lp, (unsigned char *)"f", 1);
    lp = lpAppendInteger(lp, 0);

    /* Two records, each reusing the primary field, so lp-count is 1 field
     * plus the three fixed elements. */
    for (int i = 0; i < 2; i++) {
        int deleted = i == 0 ? first_deleted : second_deleted;
        long long flags = TEST_STREAM_ITEM_FLAG_SAMEFIELDS;
        if (deleted) flags |= TEST_STREAM_ITEM_FLAG_DELETED;

        lp = lpAppendInteger(lp, flags);
        lp = lpAppendInteger(lp, 0); /* ms diff */
        lp = lpAppendInteger(lp, i); /* seq diff */
        lp = lpAppend(lp, (unsigned char *)(i == 0 ? "v1" : "v2"), 2);
        lp = lpAppendInteger(lp, 4);
    }

    return lp;
}

class StreamListpackIntegrityTest : public ::testing::Test {};

/* Control: the header split matches the records, so the payload is accepted.
 * This keeps the mismatch tests below honest by proving the hand-built
 * fixture is otherwise structurally valid. */
TEST_F(StreamListpackIntegrityTest, TestAcceptsMatchingLiveAndDeletedCounts) {
    unsigned char *lp = buildTwoRecordStreamListpack(2, 0, 0, 0);
    uint64_t valid_count = 0;
    ASSERT_EQ(lpLength(lp), 15u);
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 1);
    ASSERT_EQ(valid_count, 2u);
    lpFree(lp);
}

TEST_F(StreamListpackIntegrityTest, TestAcceptsMatchingDeletedRecord) {
    unsigned char *lp = buildTwoRecordStreamListpack(1, 1, 0, 1);
    uint64_t valid_count = 0;
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 1);
    ASSERT_EQ(valid_count, 1u);
    lpFree(lp);
}

/* Both records are live, but the header claims one live and one deleted. The
 * total still equals two, so a total-only check accepts this payload while the
 * live count is understated. XDEL then sees a declared live count of 1, frees
 * the whole node and destroys the record the header did not account for. */
TEST_F(StreamListpackIntegrityTest, TestRejectsUnderstatedLiveCount) {
    unsigned char *lp = buildTwoRecordStreamListpack(1, 1, 0, 0);
    uint64_t valid_count = 0;
    ASSERT_EQ(lpLength(lp), 15u);
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 0);
    lpFree(lp);
}

/* The mirrored case: one record is flagged deleted while the header claims
 * two live records and no deleted ones. The total again matches. */
TEST_F(StreamListpackIntegrityTest, TestRejectsOverstatedLiveCount) {
    unsigned char *lp = buildTwoRecordStreamListpack(2, 0, 0, 1);
    uint64_t valid_count = 0;
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 0);
    lpFree(lp);
}

/* Every record is flagged deleted while the header claims both are live. */
TEST_F(StreamListpackIntegrityTest, TestRejectsAllRecordsDeletedWithLiveHeader) {
    unsigned char *lp = buildTwoRecordStreamListpack(2, 0, 1, 1);
    uint64_t valid_count = 0;
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 0);
    lpFree(lp);
}

TEST_F(StreamListpackIntegrityTest, TestTrimCleansEmptyNodeWithTombstones) {
    stream *s = streamNew();
    streamID node_id = {5, 0};
    unsigned char key[16];
    streamEncodeID(key, &node_id);
    unsigned char *lp = buildTwoRecordStreamListpack(0, 2, 1, 1);
    uint64_t valid_count = 0;
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 1);
    ASSERT_EQ(valid_count, 0u);
    ASSERT_EQ(raxInsert(s->rax, key, sizeof(key), lp, NULL), 1);
    s->last_id = node_id;
    ASSERT_EQ(raxSize(s->rax), 1u);

    streamID minid = {6, 0};
    ASSERT_EQ(streamTrimByID(s, minid, 0), 0);
    ASSERT_EQ(raxSize(s->rax), 0u);
    freeStream(s);
}

/* A restored node may contain only its primary entry. The edge-ID helper
 * does not write an ID for this listpack, so MINID must handle it safely. */
TEST_F(StreamListpackIntegrityTest, TestTrimPrimaryOnlyNode) {
    stream *s = streamNew();
    streamID node_id = {5, 0};
    unsigned char key[16];
    streamEncodeID(key, &node_id);

    unsigned char *lp = lpNew(0);
    lp = lpAppendInteger(lp, 0); /* live */
    lp = lpAppendInteger(lp, 0); /* deleted */
    lp = lpAppendInteger(lp, 1); /* primary fields */
    lp = lpAppend(lp, (unsigned char *)"f", 1);
    lp = lpAppendInteger(lp, 0); /* primary terminator */

    uint64_t valid_count = 0;
    ASSERT_EQ(streamValidateListpackIntegrity(lp, lpBytes(lp), &valid_count), 1);
    ASSERT_EQ(valid_count, 0u);
    ASSERT_EQ(raxInsert(s->rax, key, sizeof(key), lp, NULL), 1);
    s->last_id = node_id;

    streamID minid = {6, 0};
    ASSERT_EQ(streamTrimByID(s, minid, 0), 0);
    ASSERT_EQ(raxSize(s->rax), 0u);
    freeStream(s);
}

class StreamIdTest : public ::testing::Test {};

TEST_F(StreamIdTest, TestTrimAllRequiresEveryNodeToEndBeforeCutoff) {
    stream *s = streamNew();
    robj *fields[] = {createStringObject("f", 1), createStringObject("v", 1)};
    streamID first = {5, 0}, last = {5, 3}, added;
    const long long previous_max_entries = server.stream_node_max_entries;
    server.stream_node_max_entries = 2;
    for (uint64_t seq = first.seq; seq <= last.seq; seq++) {
        streamID id = {first.ms, seq};
        EXPECT_EQ(streamAppendItem(s, fields, 1, &added, &id, 1), C_OK);
    }
    server.stream_node_max_entries = previous_max_entries;
    decrRefCount(fields[0]);
    decrRefCount(fields[1]);

    EXPECT_EQ(raxSize(s->rax), 2u);
    streamID after = {5, 4};
    EXPECT_FALSE(streamAllNodesBeforeID(s, &first));
    EXPECT_FALSE(streamAllNodesBeforeID(s, &last));
    EXPECT_TRUE(streamAllNodesBeforeID(s, &after));
    freeStream(s);
}

TEST_F(StreamIdTest, TestStreamEncodeDecodeRoundtrip) {
    streamID id = {0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL};
    unsigned char buf[16];

    streamEncodeID(buf, &id);

    streamID decoded;
    streamDecodeID(buf, &decoded);

    ASSERT_EQ(decoded.ms, id.ms);
    ASSERT_EQ(decoded.seq, id.seq);
}

TEST_F(StreamIdTest, TestStreamEncodeIDBigEndian) {
    streamID id = {0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL};
    unsigned char buf[16];

    streamEncodeID(buf, &id);

    /* Verify big-endian byte order for ms (first 8 bytes) */
    ASSERT_EQ(buf[0], 0x01);
    ASSERT_EQ(buf[1], 0x02);
    ASSERT_EQ(buf[2], 0x03);
    ASSERT_EQ(buf[3], 0x04);
    ASSERT_EQ(buf[4], 0x05);
    ASSERT_EQ(buf[5], 0x06);
    ASSERT_EQ(buf[6], 0x07);
    ASSERT_EQ(buf[7], 0x08);

    /* Verify big-endian byte order for seq (next 8 bytes) */
    ASSERT_EQ(buf[8], 0x09);
    ASSERT_EQ(buf[9], 0x0a);
    ASSERT_EQ(buf[10], 0x0b);
    ASSERT_EQ(buf[11], 0x0c);
    ASSERT_EQ(buf[12], 0x0d);
    ASSERT_EQ(buf[13], 0x0e);
    ASSERT_EQ(buf[14], 0x0f);
    ASSERT_EQ(buf[15], 0x10);
}

TEST_F(StreamIdTest, TestStreamIDLexicographicOrdering) {
    /* Big-endian encoding ensures memcmp preserves numeric order */
    streamID id_a = {100, 0};
    streamID id_b = {200, 0};
    unsigned char buf_a[16], buf_b[16];

    streamEncodeID(buf_a, &id_a);
    streamEncodeID(buf_b, &id_b);

    ASSERT_LT(memcmp(buf_a, buf_b, 16), 0);

    /* Test sequence ordering when ms is equal */
    streamID id_c = {100, 1};
    streamID id_d = {100, 2};
    unsigned char buf_c[16], buf_d[16];

    streamEncodeID(buf_c, &id_c);
    streamEncodeID(buf_d, &id_d);

    ASSERT_LT(memcmp(buf_c, buf_d, 16), 0);
}
