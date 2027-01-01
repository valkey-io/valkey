#!/bin/sh
# Ask git only when src/ sits directly under the top of a work tree, that is,
# in a checkout of Valkey itself. Outside any work tree, such as a release
# tarball, "git diff -- ../src ../deps" falls back to --no-index and compares
# src/ with deps/, which marked every tarball build made with git installed as
# dirty. Inside an unrelated repository, such as a monorepo that vendors the
# sources, git would report that repository's HEAD and changes instead.
if [ "$(git rev-parse --show-prefix 2>/dev/null)" = "src/" ]; then
    GIT_SHA1=`(git show-ref --head --hash=8 2> /dev/null || echo 00000000) | head -n1`
    GIT_DIRTY=`git diff --no-ext-diff -- ../src ../deps 2> /dev/null | wc -l`
else
    GIT_SHA1=00000000
    GIT_DIRTY=0
fi
BUILD_ID=`uname -n`"-"`date +%s`
if [ -n "$SOURCE_DATE_EPOCH" ]; then
  BUILD_ID=$(date -u -d "@$SOURCE_DATE_EPOCH" +%s 2>/dev/null || date -u -r "$SOURCE_DATE_EPOCH" +%s 2>/dev/null || date -u +%s)
fi
# CMake sets RELEASE_H_DIR to write release.h outside src/.
if [ -n "$RELEASE_H_DIR" ]; then
  cd "$RELEASE_H_DIR" || exit 1
fi
test -f release.h || touch release.h
# Already up to date? Compare whole lines: a substring match would take a
# stale dirty count such as 513041 for 0.
grep -qxF "#define REDIS_GIT_SHA1 \"$GIT_SHA1\"" release.h && \
grep -qxF "#define REDIS_GIT_DIRTY \"$GIT_DIRTY\"" release.h && exit 0
echo "#define REDIS_GIT_SHA1 \"$GIT_SHA1\"" > release.h
echo "#define REDIS_GIT_DIRTY \"$GIT_DIRTY\"" >> release.h
echo "#define REDIS_BUILD_ID \"$BUILD_ID\"" >> release.h
echo "#include \"version.h\"" >> release.h
echo "#define REDIS_BUILD_ID_RAW SERVER_NAME VALKEY_VERSION REDIS_BUILD_ID REDIS_GIT_DIRTY REDIS_GIT_SHA1" >> release.h
# Force recompile of release.c. The CMake build tracks release.h itself.
[ -n "$RELEASE_H_DIR" ] || touch release.c
