/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include "server.h"

/* Command table types: non-static globals in server.c that are not declared
 * in server.h. The command lookup tests below build small command tables by
 * hand, so they need the symbols directly. */
extern hashtableType commandSetType;
extern hashtableType originalCommandSetType;
}

class ObjectTest : public ::testing::Test {
};

TEST_F(ObjectTest, object_with_key) {
    sds key = sdsnew("foo");
    robj *val = createStringObject("bar", strlen("bar"));
    ASSERT_EQ(val->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_EQ(sdslen((sds)objectGetVal(val)), 3u);

    /* Prevent objectSetKeyAndExpire from freeing the old val when reallocating it. */
    incrRefCount(val);

    robj *o = objectSetKeyAndExpire(val, key, -1);
    ASSERT_EQ(o->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_NE(objectGetKey(o), nullptr);

    /* Check embedded key "foo" */
    ASSERT_EQ(sdslen(objectGetKey(o)), 3u);
    ASSERT_EQ(sdslen(key), 3u);
    ASSERT_EQ(sdscmp(objectGetKey(o), key), 0);
    ASSERT_EQ(strcmp(objectGetKey(o), "foo"), 0);

    /* Check embedded value "bar" (EMBSTR content) */
    ASSERT_EQ(sdscmp((sds)objectGetVal(o), (sds)objectGetVal(val)), 0);
    ASSERT_EQ(strcmp((const char *)objectGetVal(o), "bar"), 0);
    ASSERT_EQ(sdslen((sds)objectGetVal(o)), 3u);

    /* Either they're two separate objects, or one object with refcount == 2. */
    if (o == val) {
        ASSERT_EQ((unsigned)o->refcount, 2u);
    } else {
        ASSERT_EQ((unsigned)o->refcount, 1u);
        ASSERT_EQ((unsigned)val->refcount, 1u);
    }

    /* Free them. */
    sdsfree(key);
    decrRefCount(val);
    decrRefCount(o);
}

TEST_F(ObjectTest, embedded_string_with_key) {
    /* key of length 32 - type 8 */
    sds key = sdsnew("k:123456789012345678901234567890");
    ASSERT_EQ(sdslen(key), 32u);

    /* 32B key and 79B value should be embedded within 128B. Contents:
     * - 8B robj (no ptr) + 1B key header size
     * - 3B key header + 32B key + 1B null terminator
     * - 3B val header + 79B val + 1B null terminator
     * because no pointers are stored, there is no difference for 32 bit builds*/
    const char *short_value = "1234567890123456789012345678901234567890123456789012345678901234567890123456789";
    ASSERT_EQ(strlen(short_value), 79u);
    robj *short_val_obj = createStringObject(short_value, strlen(short_value));
    robj *embstr_obj = objectSetKeyAndExpire(short_val_obj, key, -1);
    ASSERT_EQ(embstr_obj->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_EQ(sdslen(objectGetKey(embstr_obj)), 32u);
    ASSERT_EQ(sdscmp(objectGetKey(embstr_obj), key), 0);
    ASSERT_EQ(sdslen((sds)objectGetVal(embstr_obj)), 79u);
    ASSERT_EQ(strcmp((const char *)objectGetVal(embstr_obj), short_value), 0);

    /* value of length 80 cannot be embedded with other contents within 128B */
    const char *longer_value = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
    ASSERT_EQ(strlen(longer_value), 80u);
    robj *longer_val_obj = createStringObject(longer_value, strlen(longer_value));
    robj *raw_obj = objectSetKeyAndExpire(longer_val_obj, key, -1);
    ASSERT_EQ(raw_obj->encoding, (unsigned)OBJ_ENCODING_RAW);
    ASSERT_EQ(sdslen(objectGetKey(raw_obj)), 32u);
    ASSERT_EQ(sdscmp(objectGetKey(raw_obj), key), 0);
    ASSERT_EQ(sdslen((sds)objectGetVal(raw_obj)), 80u);
    ASSERT_EQ(strcmp((const char *)objectGetVal(raw_obj), longer_value), 0);

    sdsfree(key);
    decrRefCount(embstr_obj);
    decrRefCount(raw_obj);
}

TEST_F(ObjectTest, embedded_string_with_key_and_expire) {
    /* key of length 32 - type 8 */
    sds key = sdsnew("k:123456789012345678901234567890");
    ASSERT_EQ(sdslen(key), 32u);

    /* 32B key and 71B value should be embedded within 128B. Contents:
     * - 8B robj (no ptr) + 8B expire + 1B key header size
     * - 3B key header + 32B key + 1B null terminator
     * - 3B val header + 71B val + 1B null terminator
     * because no pointers are stored, there is no difference for 32 bit builds*/
    const char *short_value = "12345678901234567890123456789012345678901234567890123456789012345678901";
    ASSERT_EQ(strlen(short_value), 71u);
    robj *short_val_obj = createStringObject(short_value, strlen(short_value));
    robj *embstr_obj = objectSetKeyAndExpire(short_val_obj, key, 128);
    ASSERT_EQ(embstr_obj->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_EQ(sdslen(objectGetKey(embstr_obj)), 32u);
    ASSERT_EQ(sdscmp(objectGetKey(embstr_obj), key), 0);
    ASSERT_EQ(sdslen((sds)objectGetVal(embstr_obj)), 71u);
    ASSERT_EQ(strcmp((const char *)objectGetVal(embstr_obj), short_value), 0);

    /* value of length 72 cannot be embedded with other contents within 128B */
    const char *longer_value = "123456789012345678901234567890123456789012345678901234567890123456789012";
    ASSERT_EQ(strlen(longer_value), 72u);
    robj *longer_val_obj = createStringObject(longer_value, strlen(longer_value));
    robj *raw_obj = objectSetKeyAndExpire(longer_val_obj, key, 128);
    ASSERT_EQ(raw_obj->encoding, (unsigned)OBJ_ENCODING_RAW);
    ASSERT_EQ(sdslen(objectGetKey(raw_obj)), 32u);
    ASSERT_EQ(sdscmp(objectGetKey(raw_obj), key), 0);
    ASSERT_EQ(sdslen((sds)objectGetVal(raw_obj)), 72u);
    ASSERT_EQ(strcmp((const char *)objectGetVal(raw_obj), longer_value), 0);

    sdsfree(key);
    decrRefCount(embstr_obj);
    decrRefCount(raw_obj);
}

TEST_F(ObjectTest, embedded_value) {
    /* with only value there is only 12B overhead, so we can embed up to 52B.
     * 8B robj (no ptr) + 3B val header + 52B val + 1B null terminator */
    const char *val = "v:12345678901234567890123456789012345678901234567890";
    ASSERT_EQ(strlen(val), 52u);
    robj *embstr_obj = createStringObject(val, strlen(val));
    ASSERT_EQ(embstr_obj->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_EQ(sdslen((sds)objectGetVal(embstr_obj)), 52u);
    ASSERT_EQ(strcmp((const char *)objectGetVal(embstr_obj), val), 0);

    decrRefCount(embstr_obj);
}

TEST_F(ObjectTest, unembed_value) {
    const char *short_value = "embedded value";
    robj *short_val_obj = createStringObject(short_value, strlen(short_value));
    sds key = sdsnew("embedded key");
    long long expire = 155;

    robj *obj = objectSetKeyAndExpire(short_val_obj, key, expire);
    ASSERT_EQ(obj->encoding, (unsigned)OBJ_ENCODING_EMBSTR);
    ASSERT_EQ(strcmp((const char *)objectGetVal(obj), short_value), 0);
    ASSERT_EQ(sdscmp(objectGetKey(obj), key), 0);
    ASSERT_EQ(objectGetExpire(obj), expire);
    ASSERT_NE(objectGetVal(obj), short_value);

    /* Unembed the value - it uses a separate allocation now.
     * the other embedded data gets shifted, so check them too */
    objectUnembedVal(obj);
    ASSERT_EQ(obj->encoding, (unsigned)OBJ_ENCODING_RAW);
    ASSERT_EQ(strcmp((const char *)objectGetVal(obj), short_value), 0);
    ASSERT_EQ(sdscmp(objectGetKey(obj), key), 0);
    ASSERT_EQ(objectGetExpire(obj), expire);
    ASSERT_NE(objectGetVal(obj), short_value); /* different allocation, different copy */

    sdsfree(key);
    decrRefCount(obj);
}

/* Command names are looked up in the command tables wrapped in static string
 * objects (see lookupCommandBySdsLogic). The tests below check that the names
 * are compared by their full length, like they are hashed. */

/* Counts the names made of "xread", a NUL byte and four hex digits that are
 * looked up as a command in 'commands'. */
static int countNamesWithNulByteFound(hashtable *commands) {
    int found = 0;
    for (unsigned int i = 0; i <= 0xffff; i++) {
        sds name = sdscatprintf(sdsnewlen("xread\0", 6), "%04x", i);
        if (lookupCommandBySdsLogic(commands, name) != NULL) found++;
        sdsfree(name);
    }
    return found;
}

TEST(CommandLookupTest, TestNameWithEmbeddedNulByte) {
    struct serverCommand xread;
    memset(&xread, 0, sizeof(xread));
    xread.declared_name = "xread";
    xread.fullname = sdsnew("xread");
    xread.current_name = xread.fullname;

    /* A table holding one command has one bucket, so a lookup compares its
     * name with the command's name whenever the hash byte kept in the bucket
     * matches, which is the case for one name in 256. */
    hashtable *commands = hashtableCreate(&commandSetType);
    hashtable *orig_commands = hashtableCreate(&originalCommandSetType);
    EXPECT_TRUE(hashtableAdd(commands, &xread));
    EXPECT_TRUE(hashtableAdd(orig_commands, &xread));

    /* The name alone is found, whatever its case. */
    sds name = sdsnew("XREAD");
    EXPECT_EQ(lookupCommandBySdsLogic(commands, name), &xread);
    EXPECT_EQ(lookupCommandBySdsLogic(orig_commands, name), &xread);
    sdsfree(name);

    /* A name that continues after a NUL byte is another name. */
    EXPECT_EQ(countNamesWithNulByteFound(commands), 0);
    EXPECT_EQ(countNamesWithNulByteFound(orig_commands), 0);

    hashtableRelease(commands);
    hashtableRelease(orig_commands);
    sdsfree(xread.fullname);
}

TEST(CommandLookupTest, TestRenamedToNameWithEmbeddedNulByte) {
    struct serverCommand xread;
    memset(&xread, 0, sizeof(xread));
    xread.declared_name = "xread";
    xread.fullname = sdsnew("xread");
    xread.current_name = sdscatprintf(sdsnewlen("xread\0", 6), "%04x", 0xbeefU);

    hashtable *commands = hashtableCreate(&commandSetType);
    EXPECT_TRUE(hashtableAdd(commands, &xread));

    /* Of the names that differ only after the NUL byte, the one the command
     * was renamed to is the only one found. */
    EXPECT_EQ(lookupCommandBySdsLogic(commands, xread.current_name), &xread);
    EXPECT_EQ(countNamesWithNulByteFound(commands), 1);

    hashtableRelease(commands);
    sdsfree(xread.current_name);
    sdsfree(xread.fullname);
}
