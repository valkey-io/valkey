/*
 * Copyright (c) Valkey Contributors
 * All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "generated_wrappers.hpp"
extern "C" {
#include "eval.h"
#include "server.h"
}

/* evalReset resets every scripting engine through the engine manager. The mock
 * stands in for the engines, so a test can change lua-enable-insecure-api right
 * before and after the point where Lua reads it during a reset. */
static int resets;
static int lua_built_with;

static void applySetting(int value) {
    /* What an applied CONFIG SET lua-enable-insecure-api does to the server state. */
    server.lua_enable_insecure_api = value;
    server.lua_insecure_api_gen++;
}

/* First reset: one engine sets yes before Lua rebuilds, another sets it back to
 * no after. Later resets change nothing. */
static void enginesUndoChangeWithinFirstReset(engineIterCallback callback, void *context) {
    (void)callback;
    (void)context;
    resets++;
    if (resets == 1) applySetting(1);
    lua_built_with = server.lua_enable_insecure_api;
    if (resets == 1) applySetting(0);
}

static void enginesChangeNothing(engineIterCallback callback, void *context) {
    (void)callback;
    (void)context;
    resets++;
    lua_built_with = server.lua_enable_insecure_api;
}

class EvalResetTest : public ::testing::Test {
  protected:
    MockValkey mock;

    void SetUp() override {
        resets = 0;
        lua_built_with = -1;
        server.lua_enable_insecure_api = 0;
        server.lua_insecure_api_current = 0;
        evalInit();
    }
};

TEST_F(EvalResetTest, SettingChangedAndUndoneWithinResetRebuildsAgain) {
    EXPECT_CALL(mock, scriptingEngineManagerForEachEngine(_, _)).WillRepeatedly(Invoke(enginesUndoChangeWithinFirstReset));
    evalReset(0);
    /* Lua was built with yes in the first pass, so a second pass rebuilds it with no. */
    EXPECT_EQ(resets, 2);
    EXPECT_EQ(lua_built_with, 0);
    EXPECT_EQ(server.lua_insecure_api_current, lua_built_with);
}

TEST_F(EvalResetTest, UnchangedSettingResetsOnce) {
    EXPECT_CALL(mock, scriptingEngineManagerForEachEngine(_, _)).WillRepeatedly(Invoke(enginesChangeNothing));
    evalReset(0);
    EXPECT_EQ(resets, 1);
    EXPECT_EQ(server.lua_insecure_api_current, 0);
}
