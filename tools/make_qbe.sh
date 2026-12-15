#!/bin/sh
# Build the QBE backend (a pinned commit) into .qbe-build/qbe.
# QBE: the compiler backend from https://c9x.me/compile/ — "A Quick Backend".
# License: see vendor/qbe LICENSE
#
# A local patch (tools/qbe-const-div.patch) adds strength reduction of
# constant division/remainder to the amd64 instruction selector: constants
# become a magic multiply (one hardware `mul`) or a shift instead of idiv.
set -e
REPO=https://github.com/ibara/qbe
COMMIT=cd778b44ba11925d65ee10ff29fe22d4a45809dd
BUILD_DIR=.qbe-build
QBE_DIR=$BUILD_DIR/qbe
PATCH=$(cd "$(dirname "$0")" && pwd)/qbe-const-div.patch
case "${OS:-}" in Windows_NT) EXE=.exe ;; *) EXE= ;; esac

if [ -x "$QBE_DIR/qbe$EXE" ]; then
    if grep -q seldivmagic "$QBE_DIR/amd64/isel.c" 2>/dev/null; then
        echo "qbe already built: $QBE_DIR/qbe$EXE"
        exit 0
    fi
    # Existing build predates the patch: apply it and rebuild.
    echo "qbe: applying strength-reduction patch to existing build..."
    git -C "$QBE_DIR" apply "$PATCH"
    make -C "$QBE_DIR" -j$(nproc 2>/dev/null || echo 4)
    echo "qbe built: $QBE_DIR/qbe$EXE"
    exit 0
fi

mkdir -p $BUILD_DIR
if [ ! -d "$QBE_DIR" ]; then
    echo "cloning qbe (pinned $COMMIT)..."
    git clone --filter=blob:none $REPO $QBE_DIR
fi
cd $QBE_DIR
git fetch --depth 1 origin $COMMIT 2>/dev/null || true
git checkout $COMMIT
git apply "$PATCH"
make -j$(nproc 2>/dev/null || echo 4)
echo "qbe built: $QBE_DIR/qbe$EXE"
